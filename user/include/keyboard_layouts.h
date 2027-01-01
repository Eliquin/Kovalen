/*
 * keyboard_layouts.h - the keyboard layouts the kernel's input hub knows
 * (src/input/keymap.c), by the name SYS_INPUT_CONFIG's
 * INPUT_CONFIG_SET_LAYOUT takes, for Settings > Keyboard and `keymap`.
 *
 * There is no system call that lists them: the list is short and changes
 * only with the kernel, so it is written here once. The kernel test
 * every_keyboard_layout_name_is_one_the_kernel_knows (src/input/
 * input_test.c) fails when the two lists differ.
 */
#ifndef KEYBOARD_LAYOUTS_H
#define KEYBOARD_LAYOUTS_H

static const struct {
    const char *name;               /* as the kernel knows it */
    const char *description;
} keyboard_layouts[] = {
    { "us", "English (United States)" },
    { "uk", "English (United Kingdom)" },
    { "de", "German (QWERTZ)" },
    { "fr", "French (AZERTY)" },
    { "es", "Spanish (Spain)" },
    { "pl", "Polish (Programmers)" },
    { "ro", "Romanian (Programmers)" },
};
#define KEYBOARD_LAYOUT_COUNT ((int)(sizeof keyboard_layouts / sizeof keyboard_layouts[0]))

#endif
