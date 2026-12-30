/*
 * presses_test.c - the kernel shell's Ctrl+C counts (shell/presses.h).
 *
 *   ctrl_c_stops_a_program_that_hands_the_keyboard_on_and_on   a program
 *       ignoring SIGINT that gives the keyboard to a new child at every
 *       press is still ended at the third (fresh review of K892)
 *   ctrl_c_three_times_in_a_row_ends_the_program_that_has_the_keyboard
 *   ctrl_c_for_one_program_after_another_never_ends_the_shell   kosh at
 *       its prompt between them: at rest, the count starts again
 */
#include "test/ktest.h"
#include "shell/presses.h"

#define OURS 100

KTEST(ctrl_c_stops_a_program_that_hands_the_keyboard_on_and_on)
{
    struct press_count c;
    press_count_start(&c);
    /* Each press finds a new child in front; between them the keyboard
     * is never at rest (never with ours, Ctrl+C never a byte). */
    KCHECK_EQ(press_count_press(&c, 201, OURS), PRESS_SIGNAL);
    press_count_poll(&c, false);
    KCHECK_EQ(press_count_press(&c, 202, OURS), PRESS_SIGNAL);
    press_count_poll(&c, false);
    KCHECK_EQ(press_count_press(&c, 203, OURS), PRESS_KILL_OURS);
}

KTEST(ctrl_c_three_times_in_a_row_ends_the_program_that_has_the_keyboard)
{
    struct press_count c;
    press_count_start(&c);
    /* A child of ours ignoring SIGINT gets all three, even with the
     * other count started again in between: the child is ended, not
     * ours. */
    KCHECK_EQ(press_count_press(&c, 300, OURS), PRESS_SIGNAL);
    press_count_poll(&c, true);
    KCHECK_EQ(press_count_press(&c, 300, OURS), PRESS_SIGNAL);
    press_count_poll(&c, true);
    KCHECK_EQ(press_count_press(&c, 300, OURS), PRESS_KILL_HOLDER);
    /* Ours itself, three in a row: ours. */
    press_count_start(&c);
    press_count_press(&c, OURS, OURS);
    press_count_poll(&c, true);
    press_count_press(&c, OURS, OURS);
    press_count_poll(&c, true);
    KCHECK_EQ(press_count_press(&c, OURS, OURS), PRESS_KILL_OURS);
}

KTEST(ctrl_c_for_one_program_after_another_never_ends_the_shell)
{
    struct press_count c;
    press_count_start(&c);
    for (int64_t program = 400; program < 420; program++) {
        KCHECK_EQ(press_count_press(&c, program, OURS), PRESS_SIGNAL);
        press_count_poll(&c, false);    /* it ends ...                   */
        press_count_poll(&c, true);     /* ... kosh at its prompt: a byte */
    }
}
