/*
 * handover_test.c - the keyboard's hand-over chain (proc/handover.h).
 *
 *   keyboard_comes_back_through_a_chain_of_hand_overs   kosh -> su -> kosh:
 *       each end gives it back one step (it once went nowhere after two)
 *   keyboard_taken_back_drops_the_steps_above           taking it back,
 *       the kernel setting it, a chain deeper than the stack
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
