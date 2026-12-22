/*
 * proc/handover.h - who handed a console's keyboard to whom (SYS_CONSOLE_MODE's
 * CONSOLE_FOREGROUND_SET), as a short stack.
 *
 * A shell hands the keyboard to the program it starts; that program may
 * hand it on (su and sudo give it to the program they start: G8d stage
 * 4). When the program in front ends, the keyboard goes back to the one
 * that handed it over, and when that one ends, to the one before it.
 * With a single "handed by" (as before) a chain of two lost its way back:
 * kosh -> su -> kosh, and after both ended nobody had the keyboard (the
 * terminal su test found it). The callers hold the lock of what the
 * stack belongs to (a terminal's, or the process lock for the screen).
 */
#ifndef PROC_HANDOVER_H
#define PROC_HANDOVER_H

#include <stdint.h>

#define HANDOVER_DEPTH 16       /* deeper chains forget their oldest step */

struct handover {
    int64_t  by[HANDOVER_DEPTH];        /* by[depth - 1]: the latest */
    unsigned depth;
};

/* The one who handed the keyboard to the program in front now (0: the
 * kernel did, or nobody). */
static inline int64_t handover_top(const struct handover *h)
{
    return h->depth > 0 ? h->by[h->depth - 1] : 0;
}

/* `foreground` becomes `pid`, handed over by `by` (0: the kernel set it:
 * the chain starts again). Taking it back (pid == by) drops the steps
 * from `by` up, if `by` is in the chain. */
static inline void handover_give(struct handover *h, int64_t *foreground, int64_t pid,
                                 int64_t by)
{
    if (by == 0) {
        h->depth = 0;
    } else if (pid == by) {
        for (unsigned i = h->depth; i > 0; i--) {
            if (h->by[i - 1] == by) {
                h->depth = i - 1;
                break;
            }
        }
    } else if (*foreground != pid) {
        if (h->depth == HANDOVER_DEPTH) {
            for (unsigned i = 1; i < HANDOVER_DEPTH; i++)
                h->by[i - 1] = h->by[i];
            h->depth--;
        }
        h->by[h->depth++] = by;
    }
    *foreground = pid;
}

/* `pid` ended: if it was in front, the keyboard goes back one step.
 * Returns the pid it went to, or 0 (nothing changed). */
static inline int64_t handover_ended(struct handover *h, int64_t *foreground, int64_t pid)
{
    if (*foreground != pid || h->depth == 0)
        return 0;
    int64_t to = h->by[--h->depth];
    *foreground = to;
    return to;
}

#endif
