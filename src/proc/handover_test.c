/*
 * handover_test.c - the keyboard's hand-over chain (proc/handover.h).
 *
 *   keyboard_comes_back_through_a_chain_of_hand_overs   kosh -> su -> kosh:
 *       each end gives it back one step (it once went nowhere after two)
 *   keyboard_taken_back_drops_the_steps_above           taking it back,
 *       the kernel setting it, a chain deeper than the stack
 *   keyboard_comes_back_when_su_hands_over_too_late      su's hand-over
 *       refused (its kosh had handed it on first), then su taking it for
 *       itself: it comes back to the first kosh (K892)
 *   keyboard_skips_a_program_that_ended_before_its_child   a program
 *       that handed the keyboard on and ended first is left out when its
 *       child ends (fresh review of K892)
 */
#include "test/ktest.h"
#include "proc/handover.h"

KTEST(keyboard_comes_back_through_a_chain_of_hand_overs)
{
    struct handover h = { .depth = 0 };
    int64_t fg = 0;
    handover_give(&h, &fg, 10, 0);          /* the kernel: kosh (10) in front */
    handover_give(&h, &fg, 20, 10);         /* kosh hands it to su (20)        */
    handover_give(&h, &fg, 30, 20);         /* su to the new kosh (30)         */
    KCHECK_EQ(fg, 30);
    KCHECK_EQ(handover_top(&h), 20);
    KCHECK_EQ(handover_ended(&h, &fg, 30), 20);
    KCHECK_EQ(fg, 20);
    KCHECK_EQ(handover_top(&h), 10);
    /* su asks for it back although it has it: nothing changes. */
    handover_give(&h, &fg, 20, 20);
    KCHECK_EQ(fg, 20);
    KCHECK_EQ(handover_top(&h), 10);
    KCHECK_EQ(handover_ended(&h, &fg, 20), 10);
    KCHECK_EQ(fg, 10);
    KCHECK_EQ(h.depth, 0u);
    /* A program not in front ending changes nothing. */
    KCHECK_EQ(handover_ended(&h, &fg, 99), 0);
    KCHECK_EQ(fg, 10);
}

KTEST(keyboard_taken_back_drops_the_steps_above)
{
    struct handover h = { .depth = 0 };
    int64_t fg = 0;
    handover_give(&h, &fg, 10, 0);
    handover_give(&h, &fg, 20, 10);
    handover_give(&h, &fg, 30, 20);
    /* kosh (10) takes it back from both. */
    handover_give(&h, &fg, 10, 10);
    KCHECK_EQ(fg, 10);
    KCHECK_EQ(h.depth, 0u);
    /* The kernel sets it: the chain starts again. */
    handover_give(&h, &fg, 20, 10);
    handover_give(&h, &fg, 40, 0);
    KCHECK_EQ(h.depth, 0u);
    KCHECK_EQ(handover_ended(&h, &fg, 40), 0);
    /* Deeper than the stack: the oldest steps are forgotten, the newest kept. */
    fg = 1;
    h.depth = 0;
    for (int64_t i = 1; i <= HANDOVER_DEPTH + 4; i++)
        handover_give(&h, &fg, i + 1, i);
    KCHECK_EQ(h.depth, (unsigned)HANDOVER_DEPTH);
    KCHECK_EQ(handover_top(&h), HANDOVER_DEPTH + 4);
    KCHECK_EQ(handover_ended(&h, &fg, HANDOVER_DEPTH + 5), HANDOVER_DEPTH + 4);
}

/* What the su in a terminal test did on 4 CPUs (K892): su (20) started
 * kosh (30), which got a command before su handed it the keyboard and
 * handed it to whoami (40) - allowed, su was in front. su's hand-over to
 * 30 then came while 40 was in front: refused (not in front), so nothing
 * is given here. 40 ends, then 30; su takes the keyboard for itself
 * ("surely back") while kosh 10 is in front, then ends: the keyboard must
 * be kosh 10's again, or kosh 10 waits for it forever. */
KTEST(keyboard_comes_back_when_su_hands_over_too_late)
{
    struct handover h = { .depth = 0 };
    int64_t fg = 0;
    handover_give(&h, &fg, 10, 0);          /* the kernel: kosh (10)           */
    handover_give(&h, &fg, 20, 10);         /* kosh to su (20)                 */
    handover_give(&h, &fg, 40, 30);         /* su's kosh (30) to whoami (40)   */
    KCHECK_EQ(handover_ended(&h, &fg, 40), 30);
    handover_give(&h, &fg, 30, 30);         /* kosh 30: "surely back"          */
    KCHECK_EQ(fg, 30);
    KCHECK_EQ(handover_ended(&h, &fg, 30), 10);  /* exit: past su, to kosh 10 */
    KCHECK_EQ(fg, 10);
    handover_give(&h, &fg, 20, 20);         /* su: "surely back"               */
    KCHECK_EQ(fg, 20);
    KCHECK_EQ(handover_top(&h), 10);        /* ... taken from kosh 10           */
    KCHECK_EQ(handover_ended(&h, &fg, 20), 10);
    KCHECK_EQ(fg, 10);
    KCHECK_EQ(h.depth, 0u);
    /* In front already: still nothing changes (the first test's case). */
    handover_give(&h, &fg, 10, 10);
    KCHECK_EQ(fg, 10);
    KCHECK_EQ(h.depth, 0u);
}

/* kosh (10) hands the keyboard to a program (20), which hands it to its
 * child (30) and ends while 30 is in front. When 30 ends the keyboard
 * must go to kosh, not to 20, which is gone. */
KTEST(keyboard_skips_a_program_that_ended_before_its_child)
{
    struct handover h = { .depth = 0 };
    int64_t fg = 0;
    handover_give(&h, &fg, 10, 0);
    handover_give(&h, &fg, 20, 10);
    handover_give(&h, &fg, 30, 20);
    KCHECK_EQ(handover_ended(&h, &fg, 20), 0);  /* not in front: fg stays */
    KCHECK_EQ(fg, 30);
    KCHECK_EQ(handover_top(&h), 10);
    KCHECK_EQ(handover_ended(&h, &fg, 30), 10);
    KCHECK_EQ(fg, 10);
    KCHECK_EQ(h.depth, 0u);
}
