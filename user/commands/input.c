/*
 * input - the keyboard and the mouse as the kernel's input hub sees them
 * (G8d: the kernel shell's `input`, as a program): the devices found, the
 * layout, where the pointer is, which locks are on, who has the keyboard
 * (a program, the agent it runs as, the secure screen or a lock), a
 * program barred by Ctrl+Alt+Backspace, and the console's dropped typing.
 *
 * What is being typed - the keys held down and the event counts - is
 * root's only: the kernel leaves it out of SYS_INPUT_STATE for anyone
 * else (audit 2, G8b), so this program says so instead of printing zeros.
 * The owner's name follows the kernel's rule (INPUT_CONFIG_GET_OWNER).
 */
#include "command.h"
#include "lib/key_names.h"

static struct command c = {
    .name = "input",
    .group = HELP_GROUP_HARDWARE,
    .usage = "input",
    .about = "Prints the keyboard and mouse, the pointer, the locks and who has the keyboard.",
    .options = COMMAND_JSON,
};

static const char *mouse_kind(uint32_t devices)
{
    return (devices & INPUT_DEVICE_5BUTTONS) ? "wheel, 5 buttons"
         : (devices & INPUT_DEVICE_WHEEL)    ? "wheel, 3 buttons"
                                             : "3 buttons";
}

static const char *on_off(bool on) { return on ? "on" : "off"; }

static void owner_text(const struct input_owner *o, bool json)
{
    const char *who = (o->flags & INPUT_OWNER_SECURE) ? "secure screen"
                    : (o->flags & INPUT_OWNER_HOLD)   ? "nobody (locked)"
                    : (o->flags & INPUT_OWNER_GRAB)   ? "program"
                                                      : "console";
    if (json) {
        json_object(&c, "owner");
        json_string(&c, "kind", who);
        if (o->flags & (INPUT_OWNER_SECURE | INPUT_OWNER_GRAB))
            json_int(&c, "pid", o->pid);
        if ((o->flags & INPUT_OWNER_GRAB) && o->name[0] != '\0')
            json_string(&c, "name", o->name);
        if ((o->flags & INPUT_OWNER_GRAB) && o->agent != 0)
            json_uint(&c, "agent", o->agent);
        json_end_object(&c);
        if (o->flags & INPUT_OWNER_BARRED)
            json_int(&c, "barred_pid", o->barred_pid);
        else
            json_null(&c, "barred_pid");
        json_uint(&c, "console_dropped", o->console_dropped);
        return;
    }
    if (o->flags & INPUT_OWNER_SECURE)
        command_print(&c, "Owner:    the secure screen (process %ld)\n", (long)o->pid);
    else if (o->flags & INPUT_OWNER_HOLD)
        command_print(&c, "Owner:    nobody: the session is locked\n");
    else if (o->flags & INPUT_OWNER_GRAB)
        command_print(&c, "Owner:    process %ld%s%s%s%s\n", (long)o->pid,
                      o->name[0] != '\0' ? " (" : "", o->name, o->name[0] != '\0' ? ")" : "",
                      o->agent != 0 ? ", running as an agent" : "");
    else
        command_print(&c, "Owner:    the console\n");
    if (o->flags & INPUT_OWNER_BARRED)
        command_print(&c, "Barred:   process %ld (Ctrl+Alt+Backspace) and its programs, until "
                          "the foreground is handed over\n", (long)o->barred_pid);
    command_print(&c, "Console:  %lu key sequence(s) dropped (its buffer was full)\n",
                  (unsigned long)o->console_dropped);
}

static int show(void)
{
    struct input_state s;
    struct input_owner o;
    int err = input_state(&s);
    if (err < 0) {
        command_error(&c, err, "can't read the input state");
        return 1;
    }
    err = input_owner_get(&o);
    if (err < 0) {
        command_error(&c, err, "can't read who has the keyboard");
        return 1;
    }
    s.layout[INPUT_LAYOUT_NAME_MAX - 1] = '\0';
    o.name[INPUT_OWNER_NAME_MAX - 1] = '\0';
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    bool keyboard = (s.devices & INPUT_DEVICE_KEYBOARD) != 0;
    bool mouse = (s.devices & INPUT_DEVICE_MOUSE) != 0;

    if (c.json) {
        json_object(&c, "keyboard");
        json_bool(&c, "found", keyboard);
        json_string(&c, "layout", s.layout);
        json_end_object(&c);
        json_object(&c, "mouse");
        json_bool(&c, "found", mouse);
        if (mouse) {
            json_string(&c, "kind", mouse_kind(s.devices));
            json_bool(&c, "absolute", (s.devices & INPUT_DEVICE_ABSOLUTE) != 0);
        }
        json_end_object(&c);
        json_object(&c, "pointer");
        json_int(&c, "x", s.x);
        json_int(&c, "y", s.y);
        json_uint(&c, "screen_width", s.screen_width);
        json_uint(&c, "screen_height", s.screen_height);
        json_bool(&c, "left", (s.buttons & BUTTON_LEFT) != 0);
        json_bool(&c, "middle", (s.buttons & BUTTON_MIDDLE) != 0);
        json_bool(&c, "right", (s.buttons & BUTTON_RIGHT) != 0);
        json_end_object(&c);
        json_object(&c, "locks");
        json_bool(&c, "caps", (s.modifiers & MOD_CAPS_LOCK) != 0);
        json_bool(&c, "num", (s.modifiers & MOD_NUM_LOCK) != 0);
        json_bool(&c, "scroll", (s.modifiers & MOD_SCROLL_LOCK) != 0);
        json_end_object(&c);
        owner_text(&o, true);
        if (!root) {
            json_null(&c, "keys_down");
            return 0;
        }
        json_array(&c, "keys_down");
        for (uint16_t key = 1; key < KEY_CODE_END; key++)
            if ((s.keys_down[key / 64] >> (key % 64)) & 1)
                json_string(&c, NULL, key_name(key));
        json_end_array(&c);
        json_uint(&c, "key_events", s.key_events);
        json_uint(&c, "pointer_events", s.pointer_events);
        json_uint(&c, "lost_events", s.dropped_events);
        json_bool(&c, "grabbed", s.grabbed != 0);
        return 0;
    }

    command_print(&c, "Keyboard: %s, layout %s\n", keyboard ? "PS/2" : "none", s.layout);
    if (mouse)
        command_print(&c, "Mouse:    PS/2, %s%s\n", mouse_kind(s.devices),
                      (s.devices & INPUT_DEVICE_ABSOLUTE)
                          ? "; VMware absolute pointer (no mouse capture needed)" : "");
    else
        command_print(&c, "Mouse:    none\n");
    command_print(&c, "Pointer:  %d, %d on a %u x %u screen; buttons %s%s%s\n", s.x, s.y,
                  s.screen_width, s.screen_height, (s.buttons & BUTTON_LEFT) ? "L" : "-",
                  (s.buttons & BUTTON_MIDDLE) ? "M" : "-", (s.buttons & BUTTON_RIGHT) ? "R" : "-");
    command_print(&c, "Locks:    Caps %s, Num %s, Scroll %s\n",
                  on_off(s.modifiers & MOD_CAPS_LOCK), on_off(s.modifiers & MOD_NUM_LOCK),
                  on_off(s.modifiers & MOD_SCROLL_LOCK));
    owner_text(&o, false);
    if (!root) {
        command_print(&c, "Keys down and events: root only\n");
        return 0;
    }
    command_print(&c, "Keys down:");
    bool any = false;
    for (uint16_t key = 1; key < KEY_CODE_END; key++) {
        if ((s.keys_down[key / 64] >> (key % 64)) & 1) {
            command_print(&c, " %s", key_name(key));
            any = true;
        }
    }
    command_print(&c, "%s\n", any ? "" : " none");
    command_print(&c, "Events:   %lu key, %lu pointer, %lu lost; input %s\n",
                  (unsigned long)s.key_events, (unsigned long)s.pointer_events,
                  (unsigned long)s.dropped_events,
                  s.grabbed ? "grabbed by a program" : "goes to the console");
    return 0;
}

static int selftest(void)
{
    int failures = 0;
    char out[4096];
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    const char *plain[] = { "input" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Keyboard: ") &&
                            command_contains(out, "Owner:    ") &&
                            command_contains(out, root ? "Events:   " : "root only"),
                  "the report");
    const char *json[] = { "input", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"locks\":{") &&
                            command_contains(out, root ? "\"keys_down\":[" : "\"keys_down\":null"),
                  "--json");
    const char *extra[] = { "input", "mouse" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2, "usage");
    printf("input selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 1)
        return command_usage(&c, "input takes no arguments");
    show();
    return command_end(&c);
}
