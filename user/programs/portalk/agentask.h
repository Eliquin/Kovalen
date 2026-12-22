/*
 * agentask.h - the person's answer to an agent's question (TK5b; abi/
 * agent.h AGENT_ASK, docs/AGENTS.md section 2.4).
 *
 * An agent asked for one right with a reason; the desktop starts
 * `portalk agent QUESTION` for it, as the person, and this window shows
 * the question: which agent, what it wants in plain words, its reason
 * (marked as its own words: the agent wrote it, so it may say anything),
 * and for how long. The person allows or denies. Allow is not live for
 * the first ASKING_ARM_MS after the window is really in front of the
 * person - its first frame on the screen, shown and the active window
 * (kui_app_def.shown_msg, K486), not merely after portalk started - so a
 * click or Enter meant for something else can't give an agent a right,
 * however slow the machine. When the window stops being in front
 * (another window activated, minimized), Allow goes dead again and the
 * delay starts over when it is back. Closing the window denies. Only the
 * person's own input counts here: an action from an agent (kui's
 * KUI_SOURCE_AGENT, the accessibility actions) or the program is ignored,
 * so no agent can answer its own question through the window.
 *
 * Like the chooser, the model knows nothing about the window protocol:
 * answering goes through asking.answer, so `portalk --selftest` runs it
 * headless.
 */
#ifndef PORTALK_AGENTASK_H
#define PORTALK_AGENTASK_H

#include "kovalen.h"
#include "security.h"
#include "kui/kui.h"

enum {
    ASK_MSG_ALLOW = 1,
    ASK_MSG_DENY,           /* also the window's X and Esc                  */
    ASK_MSG_ARM,            /* the timer: Allow goes live                   */
    ASK_MSG_CLOSE,          /* after an answer that couldn't be given       */
    ASK_MSG_SHOWN,          /* kui: the window is in front (1) or not (0)   */
    ASK_MSG_DURATION = 16,  /* ... + its index: a time (a radio's message
                               carries no index of its own)                 */
};

#define ASKING_ARM_MS     1000
#define ASKING_WIDTH      520       /* the window, in points                */
#define ASKING_HEIGHT     500
#define ASKING_LONG_TEXT  56        /* what it wants, longer: 5 lines        */
#define ASKING_LONG_EXTRA 64
#define ASKING_DURATIONS  5

struct asking {
    struct agent_question q;            /* what the kernel holds          */
    char     what[AGENT_GRANT_TEXT_MAX + 48];    /* in plain words        */
    uint32_t durations[ASKING_DURATIONS];        /* seconds; 0: until     */
    const char *duration_names[ASKING_DURATIONS];/*   taken back          */
    char     asked_name[40];            /* "As it asked (2 hours)"        */
    int      duration_count;
    int      duration;                  /* the chosen index               */
    bool     armed;                     /* Allow is live                  */
    int      arm_timer;                 /* its id while counting, else 0  */
    bool     over;                      /* answered, or it couldn't be    */
    int64_t  result;                    /* the answer's (a grant id, 0)   */
    char     info[160];                 /* why it couldn't be, or ""      */
    /* Give the answer (agent_answer, or the selftest's). */
    int64_t (*answer)(uint32_t question, uint32_t how, uint32_t duration_s);
};

/* Ready the dialog for `q`. The times offered: what the agent asked (if
 * it asked for a time), 10 minutes, 1 hour, 1 day, and until taken back;
 * the one chosen at first is what it asked, or else 1 hour - never
 * "until taken back" unless the person picks it. */
void asking_init(struct asking *a, const struct agent_question *q);
/* The grant in plain words ("Read and change the files in /home/x"). */
void asking_describe(const struct agent_grant *g, char *out, size_t size);
void asking_view(kui_ui *ui, const void *state, void *user);
void asking_update(kui_app *app, void *state, const struct kui_msg *m, void *user);

#endif
