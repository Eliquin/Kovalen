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

#include <stdbool.h>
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
 * from `by` up, if `by` is in the chain.
 *
 * A program that takes it for itself without being in the chain or in
 * front (allowed because a program above it is in front: su, whose own
 * hand-over came too late) takes it FROM the one in front, which gets it
 * back when it ends - like a hand-over by that one. Before, it took the
 * keyboard with no way back: su started kosh, the new kosh handed the
 * keyboard on before su's own hand-over (refused then), and when both
 * ended su was in front with nothing below it, so when su ended nobody
 * could have the keyboard and the first kosh waited forever (the su in
 * a terminal test on 4 CPUs, K892). */
static inline void handover_give(struct handover *h, int64_t *foreground, int64_t pid,
                                 int64_t by)
{
    if (by == 0) {
        h->depth = 0;
    } else if (pid == by) {
        bool in_chain = false;
        for (unsigned i = h->depth; i > 0; i--) {
            if (h->by[i - 1] == by) {
                h->depth = i - 1;
                in_chain = true;
                break;
            }
        }
        if (!in_chain && *foreground != pid && *foreground != 0) {
            if (h->depth == HANDOVER_DEPTH) {
                for (unsigned i = 1; i < HANDOVER_DEPTH; i++)
                    h->by[i - 1] = h->by[i];
                h->depth--;
            }
            h->by[h->depth++] = *foreground;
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
 * Returns the pid it went to, or 0 (nothing changed). Not in front, it
 * leaves the chain all the same: a program that handed the keyboard to
 * its child and then ended first must not get it back when the child
 * ends - nobody would have it, and the one below (kosh) would wait for
 * it forever (fresh review of K892). The keyboard then goes to the one
 * that handed it to the ended program. */
static inline int64_t handover_ended(struct handover *h, int64_t *foreground, int64_t pid)
{
    if (*foreground != pid) {
        unsigned kept = 0;
        for (unsigned i = 0; i < h->depth; i++)
            if (h->by[i] != pid)
                h->by[kept++] = h->by[i];
        h->depth = kept;
        return 0;
    }
    if (h->depth == 0)
        return 0;
    int64_t to = h->by[--h->depth];
    *foreground = to;
    return to;
}

#endif
