/*
 * input_cmds.c - shell commands for the keyboard and mouse.
 *
 *   keymap          list the keyboard layouts, marking the current one
 *   keymap de       switch to the German layout (takes effect at once)
 *   input           what devices were found, where the pointer is, which
 *                   modifiers and locks are on, how many events so far
 */
#include "shell/input_cmds.h"
#include "input/input.h"
#include "input/keymap.h"
#include "lib/key_names.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "proc/cred.h"
#include "proc/syscall_input.h"

void cmd_keymap(const char *args)
{
    while (*args == ' ')
        args++;
    if (*args == '\0') {
        const struct keymap *current = input_layout();
        kprintf("Keyboard layouts (change with 'keymap NAME'):\n");
        for (size_t i = 0; i < keymap_count(); i++) {
            const struct keymap *map = keymap_at(i);
            kprintf("  %c %-4s %s\n", map == current ? '*' : ' ',
                    keymap_name(map), keymap_description(map));
        }
        return;
    }
    char name[16];
    size_t length = 0;
    while (args[length] != '\0' && args[length] != ' ' && length + 1 < sizeof name) {
        name[length] = args[length];
        length++;
    }
    name[length] = '\0';
    struct cred me = cred_current();
    if (!input_may_configure(&me)) {    /* as SYS_INPUT_CONFIG (audit 2) */
        kprintf("keymap: only the person logged in, or root, may change the layout\n");
        return;
    }
    if (input_set_layout(name) < 0) {
        kprintf("keymap: no layout called '%s' (type 'keymap' for the list)\n", name);
        return;
    }
    kprintf("Keyboard layout: %s (%s)\n", name, keymap_description(input_layout()));
}

void cmd_input(const char *args)
{
    (void)args;
    struct input_state s;
    /* What is being typed only for root, as for programs (audit 2). */
    struct cred me = cred_current();
    bool root = cred_is_root(&me);
    input_get_state_for(&s, 0, root);

    kprintf("Keyboard: %s, layout %s\n",
            (s.devices & INPUT_DEVICE_KEYBOARD) ? "PS/2" : "none", s.layout);
    if (s.devices & INPUT_DEVICE_MOUSE)
        kprintf("Mouse:    PS/2, %s%s\n",
                (s.devices & INPUT_DEVICE_5BUTTONS) ? "wheel, 5 buttons"
                : (s.devices & INPUT_DEVICE_WHEEL) ? "wheel, 3 buttons" : "3 buttons",
                (s.devices & INPUT_DEVICE_ABSOLUTE)
                    ? "; VMware absolute pointer (no mouse capture needed)" : "");
    else
        kprintf("Mouse:    none\n");
    kprintf("Pointer:  %d, %d on a %u x %u screen; buttons %s%s%s\n",
            s.x, s.y, s.screen_width, s.screen_height,
            (s.buttons & BUTTON_LEFT) ? "L" : "-",
            (s.buttons & BUTTON_MIDDLE) ? "M" : "-",
            (s.buttons & BUTTON_RIGHT) ? "R" : "-");
    kprintf("Locks:    Caps %s, Num %s, Scroll %s\n",
            (s.modifiers & MOD_CAPS_LOCK) ? "on" : "off",
            (s.modifiers & MOD_NUM_LOCK) ? "on" : "off",
            (s.modifiers & MOD_SCROLL_LOCK) ? "on" : "off");
    if (!root) {
        kprintf("Keys down, pointer and events: root only\n");
        return;
    }
    kprintf("Keys down:");
    bool any = false;
    for (uint16_t key = 1; key < KEY_COUNT; key++) {
        if ((s.keys_down[key / 64] >> (key % 64)) & 1) {
            kprintf(" %s", key_name(key));
            any = true;
        }
    }
    kprintf("%s\n", any ? "" : " none");
    kprintf("Events:   %lu key, %lu pointer, %lu lost; input %s\n",
            s.key_events, s.pointer_events, s.dropped_events,
            s.grabbed ? "grabbed by a program" : "goes to the console");
}
