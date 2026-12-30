/*
 * shell/presses.h - how the kernel's shell counts Ctrl+C presses while it
 * waits for a program (shell/jobs.c wait_foreground), as a small pure
 * state machine so its rules can be tested on their own.
 *
 * Each press goes to the program that had the keyboard when it was
 * pressed (K892). Two counts decide when a press kills instead of asking
 * (SIGINT):
 *   - presses in a row on the same program: the third kills that
 *     program (one that ignores SIGINT can't hold the keyboard);
 *   - presses since the keyboard was last seen at rest: the third kills
 *     ours (the program this shell waits for), whoever had the keyboard.
 *     A program that ignores SIGINT and keeps handing the keyboard to a
 *     new short-lived child each time would otherwise never reach three
 *     on one holder, and on the screen's console (no window to close)
 *     could not be stopped at all (fresh review of K892).
 * "At rest": the shell's poll found the keyboard with ours, or Ctrl+C a
 * plain byte in the mode in force (no CONSOLE_SIGNALS) - a shell such as
 * kosh at its prompt, which reads Ctrl+C itself. So stopping one program
 * after another with Ctrl+C never ends kosh (nor the kosh that su
 * started inside it). A program could turn Ctrl+C into a byte itself to
 * reset the count, but a program in front that may do that can already
 * keep every press from being one (the console's forced signals, for a
 * barred program, count as not at rest).
 */
#ifndef SHELL_PRESSES_H
#define SHELL_PRESSES_H

#include <stdbool.h>
#include <stdint.h>

#define PRESSES_TO_KILL 3u

struct press_count {
    int64_t  holder;            /* the program the last press went to (-1: none) */
    unsigned on_holder;         /* presses in a row on it                         */
    unsigned since_back;        /* presses since ours was seen with the keyboard  */
};

enum press_action {
    PRESS_SIGNAL,               /* SIGINT to the holder and what it started */
    PRESS_KILL_HOLDER,          /* the third in a row on it                  */
    PRESS_KILL_OURS,            /* the third since ours had the keyboard     */
};

static inline void press_count_start(struct press_count *c)
{
    c->holder = -1;
    c->on_holder = 0;
    c->since_back = 0;
}

/* A poll with no press: `at_rest` as above. */
static inline void press_count_poll(struct press_count *c, bool at_rest)
{
    if (at_rest)
        c->since_back = 0;
}

/* A press that went to `holder` (ours' pid when it was ours). */
static inline enum press_action press_count_press(struct press_count *c, int64_t holder,
                                                  int64_t ours)
{
    c->on_holder = holder == c->holder ? c->on_holder + 1 : 1;
    c->holder = holder;
    c->since_back++;
    if (c->since_back >= PRESSES_TO_KILL || (c->on_holder >= PRESSES_TO_KILL && holder == ours))
        return PRESS_KILL_OURS;
    if (c->on_holder >= PRESSES_TO_KILL)
        return PRESS_KILL_HOLDER;
    return PRESS_SIGNAL;
}

#endif
