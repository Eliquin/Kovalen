/*
 * evqueue.c - which event a full wm event queue gives up (evqueue.h says
 * the ranks and why; audit 15). Pure: no state, no system calls.
 */
#include "wm/evqueue.h"

int wm_event_rank(const struct wm_event *e)
{
    switch (e->type) {
    case WM_EVENT_CHOSEN:
    case WM_EVENT_SAVED:
        return WM_RANK_ANSWER;
    case WM_EVENT_POINTER:
        if (e->input.changed == 0 && e->input.wheel == 0 && e->input.hwheel == 0)
            return WM_RANK_PASSING;             /* a move */
        /* a button let go: a drag in the program must end */
        return (e->input.changed & ~e->input.buttons) != 0 ? WM_RANK_STATE : WM_RANK_ORDINARY;
    case WM_EVENT_KEY:
        if (e->input.action == KEY_ACTION_REPEAT)
            return WM_RANK_PASSING;
        return e->input.action == KEY_ACTION_RELEASE ? WM_RANK_STATE : WM_RANK_ORDINARY;
    case WM_EVENT_FRAME:
    case WM_EVENT_DRAG_OVER:
        return WM_RANK_PASSING;
    case WM_EVENT_CLOSE:
    case WM_EVENT_FOCUS:
    case WM_EVENT_VISIBLE:
    case WM_EVENT_RESIZE:
    case WM_EVENT_GONE:
    case WM_EVENT_DRAG_LEAVE:
    case WM_EVENT_DROP:
    case WM_EVENT_DRAG_DONE:
    case WM_EVENT_SNIP:
    case WM_EVENT_ISLAND:
        return WM_RANK_STATE;
    default:
        return WM_RANK_ORDINARY;
    }
}

int wm_event_drop_pick(const uint8_t *ranks, unsigned count, int incoming)
{
    int pick = -1;
    for (unsigned i = 0; i < count; i++) {
        if (ranks[i] >= WM_RANK_ANSWER)
            continue;                           /* never an answer */
        if (pick < 0 || ranks[i] < ranks[pick])
            pick = (int)i;                      /* the oldest of the lowest */
    }
    if (pick < 0 || ranks[pick] > incoming)
        return -1;                              /* the incoming one is worth least */
    return pick;
}
