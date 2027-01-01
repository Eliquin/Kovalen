/*
 * keymap - the keyboard layouts, and switching to one (G8d: the kernel
 * shell's `keymap`, as a program).
 *
 *   keymap          list the layouts, marking the one in use
 *   keymap de       switch to the German layout, at once, everywhere
 *
 * The kernel decides who may switch (SYS_INPUT_CONFIG's
 * INPUT_CONFIG_SET_LAYOUT): root, or the logged-in person's program in
 * the foreground - which a command typed at kosh is - and nobody while
 * the secure screen or a lock has the keyboard. Like the kernel shell's
 * `keymap`, it is not remembered at the next login: Settings > Keyboard
 * is (it also writes the desktop's settings). A refusal prints the
 * kernel's reason (INPUT_CONFIG_EXPLAIN, K436).
 */
#include "command.h"
#include "keyboard_layouts.h"

static struct command c = {
    .name = "keymap",
    .group = HELP_GROUP_HARDWARE,
    .usage = "keymap [NAME]",
    .about = "Lists the keyboard layouts, or switches to one (us, uk, de, fr, es, pl, ro).",
    .options = COMMAND_JSON | COMMAND_PREVIEW,
};

static int find(const char *name)
{
    for (int i = 0; i < KEYBOARD_LAYOUT_COUNT; i++)
        if (strcmp(name, keyboard_layouts[i].name) == 0)
            return i;
    return -1;
}

static int list(void)
{
    struct input_state state;
    int err = input_state(&state);
    if (err < 0) {
        command_error(&c, err, "can't read the layout in use");
        return 1;
    }
    state.layout[INPUT_LAYOUT_NAME_MAX - 1] = '\0';
    if (c.json) {
        json_string(&c, "current", state.layout);
        json_array(&c, "layouts");
    } else {
        command_print(&c, "Keyboard layouts (change with 'keymap NAME'):\n");
    }
    for (int i = 0; i < KEYBOARD_LAYOUT_COUNT; i++) {
        bool current = strcmp(state.layout, keyboard_layouts[i].name) == 0;
        if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "name", keyboard_layouts[i].name);
            json_string(&c, "description", keyboard_layouts[i].description);
            json_bool(&c, "current", current);
            json_end_object(&c);
        } else {
            command_print(&c, "  %c %-4s %s\n", current ? '*' : ' ', keyboard_layouts[i].name,
                          keyboard_layouts[i].description);
        }
    }
    if (c.json)
        json_end_array(&c);
    return 0;
}

static int choose(const char *name)
{
    int i = find(name);
    if (i < 0) {
        command_error(&c, -ENOENT, "no layout called '%s' (type 'keymap' for the list)", name);
        return 1;
    }
    if (c.preview) {
        if (c.json)
            json_string(&c, "would_use", keyboard_layouts[i].name);
        else
            command_print(&c, "Would switch the keyboard to %s (%s).\n",
                          keyboard_layouts[i].name, keyboard_layouts[i].description);
        return 0;
    }
    int err = input_set_layout(keyboard_layouts[i].name);
    if (err == -EPERM || err == -EBUSY) {
        /* The kernel's own words for the rule that refused (K436). */
        struct input_explain why;
        const char *text = input_refusal(INPUT_EXPLAIN_SET_LAYOUT, err, &why);
        command_error(&c, err, "can't switch the layout: %s",
                      text != NULL ? text : err == -EBUSY
                          ? "the secure screen or a locked session has the keyboard"
                          : "only root or the program in the foreground of the person "
                            "logged in may switch the layout");
        return 1;
    }
    if (err < 0) {
        command_error(&c, err, "can't switch to %s", keyboard_layouts[i].name);
        return 1;
    }
    if (c.json)
        json_string(&c, "layout", keyboard_layouts[i].name);
    else
        command_print(&c, "Keyboard layout: %s (%s)\n", keyboard_layouts[i].name,
                      keyboard_layouts[i].description);
    return 0;
}

/* Switching is left out: the self-test must not change the keyboard of
 * the machine it runs on. --preview walks the same checks. */
static int selftest(void)
{
    int failures = 0;
    char out[2048];
    const char *plain[] = { "keymap" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "* ") &&
                            command_contains(out, "de   German (QWERTZ)"),
                  "the list, one marked");
    const char *json[] = { "keymap", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"current\":\"") &&
                            command_contains(out, "\"name\":\"es\""),
                  "--json");
    const char *preview[] = { "keymap", "--preview", "fr" };
    COMMAND_CHECK(failures, command_run_capture(preview, 3, out, sizeof out) == 0 &&
                            command_contains(out, "Would switch the keyboard to fr"),
                  "--preview");
    const char *unknown[] = { "keymap", "xx" };
    COMMAND_CHECK(failures, command_run_capture(unknown, 2, out, sizeof out) == 1 &&
                            command_contains(out, "no layout called 'xx'"),
                  "an unknown layout");
    const char *two[] = { "keymap", "us", "de" };
    COMMAND_CHECK(failures, command_run_capture(two, 3, out, sizeof out) == 2, "two names");
    printf("keymap selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 2)
        return command_usage(&c, "one layout at a time");
    if (argc == 2 && argv[1][0] == '-')
        return command_usage(&c, "no option %s", argv[1]);
    if (argc == 2)
        choose(argv[1]);
    else if (c.preview)
        return command_usage(&c, "--preview needs a layout");
    else
        list();
    return command_end(&c);
}
