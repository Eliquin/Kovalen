/*
 * agentask.c - the window where a person answers an agent's question
 * (TK5b; agentask.h says what and why).
 */
#include "agentask.h"
#include "look/look.h"

static const uint32_t fixed_times[] = { 10 * 60, 60 * 60, 24 * 60 * 60, 0 };
static const char *const fixed_names[] = { "10 minutes", "1 hour", "1 day",
                                           "Until you take it back" };

void asking_describe(const struct agent_grant *g, char *out, size_t size)
{
    struct agent_grant plain = *g;
    plain.duration_s = 0;               /* the time is chosen below it */
    char text[AGENT_GRANT_TEXT_MAX];
    agent_grant_format(&plain, text, sizeof text);
    if (g->kind == AGENT_GRANT_FOLDER) {
        /* The text is "read PATH" / "write PATH" (quoted with blanks). */
        const char *path = strchr(text, ' ');
        path = path != NULL ? path + 1 : text;
        snprintf(out, size, "%s %s",
                 (g->rights & AGENT_RIGHT_WRITE) ? "Read and change the files in"
                                                 : "Read the files in",
                 path);
    } else {
        const char *to = strstr(text, " to ");
        snprintf(out, size, "Use the network: %s%s",
                 g->protocol == NET_FW_PROTO_TCP ? "TCP to " :
                 g->protocol == NET_FW_PROTO_UDP ? "UDP to " : "anything to ",
                 to != NULL ? to + 4 : text);
    }
}

/* "2 hours", "90 seconds": a time as words. */
static void time_words(uint32_t s, char *out, size_t size)
{
    uint32_t n = s;
    const char *unit = "second";
    if (s % 86400 == 0) {
        n = s / 86400;
        unit = "day";
    } else if (s % 3600 == 0) {
        n = s / 3600;
        unit = "hour";
    } else if (s % 60 == 0) {
        n = s / 60;
        unit = "minute";
    }
    snprintf(out, size, "%u %s%s", n, unit, n == 1 ? "" : "s");
}

void asking_init(struct asking *a, const struct agent_question *q)
{
    int64_t (*answer)(uint32_t, uint32_t, uint32_t) = a->answer;
    memset(a, 0, sizeof *a);
    a->answer = answer;
    a->q = *q;
    /* The kernel's copy: still, never trust a string to be ended. */
    a->q.agent_name[sizeof a->q.agent_name - 1] = '\0';
    a->q.reason[sizeof a->q.reason - 1] = '\0';
    a->q.grant.path[sizeof a->q.grant.path - 1] = '\0';
    asking_describe(&a->q.grant, a->what, sizeof a->what);
    uint32_t asked = a->q.grant.duration_s;
    bool asked_listed = false;
    for (size_t i = 0; i < sizeof fixed_times / sizeof fixed_times[0]; i++)
        asked_listed |= asked == fixed_times[i];
    int n = 0;
    if (!asked_listed) {
        char words[24];
        time_words(asked, words, sizeof words);
        snprintf(a->asked_name, sizeof a->asked_name, "%s, as it asked", words);
        a->durations[n] = asked;
        a->duration_names[n++] = a->asked_name;
    }
    for (size_t i = 0; i < sizeof fixed_times / sizeof fixed_times[0]; i++) {
        a->durations[n] = fixed_times[i];
        a->duration_names[n++] = fixed_names[i];
    }
    a->duration_count = n;
    /* What it asked; for "until taken back" the person must choose it. */
    uint32_t want = asked != 0 ? asked : 60 * 60;
    for (int i = 0; i < n; i++)
        if (a->durations[i] == want)
            a->duration = i;
}

static void give(kui_app *app, struct asking *a, uint32_t how)
{
    if (a->over)
        return;
    int64_t r = a->answer != NULL ? a->answer(a->q.id, how, a->durations[a->duration]) : -ENOSYS;
    a->result = r;
    if (r >= 0) {
        kui_quit(app, how == AGENT_ANSWER_ALLOW ? 1 : 0);
        a->over = true;
        return;
    }
    /* Shown, so the person knows nothing was given (or why it wasn't). */
    a->over = true;
    if (r == -EXDEV)
        snprintf(a->info, sizeof a->info, "The folder it named leads somewhere else (a link, "
                 "or \"..\"). Nothing was given, and its question was denied.");
    else if (r == -EALREADY || r == -ENOENT)
        snprintf(a->info, sizeof a->info, "This question has ended already (it was answered, "
                 "its time ran out, or the agent was stopped). Nothing was given.");
    else
        snprintf(a->info, sizeof a->info, "The answer couldn't be given: %s. Nothing was given.",
                 error_name((int)r));
}

void asking_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct asking *a = state;
    if (m->msg >= ASK_MSG_DURATION && m->msg < ASK_MSG_DURATION + ASKING_DURATIONS) {
        int i = (int)(m->msg - ASK_MSG_DURATION);
        if (m->source == KUI_SOURCE_PERSON && !a->over && i < a->duration_count)
            a->duration = i;
        return;
    }
    /* The window in front, and the timer: ours alone (source PROGRAM,
     * which no element and no agent action sends). K486: the delay runs
     * from the moment the person can see the window and act in it; away
     * from the front, Allow is dead again. */
    if (m->msg == ASK_MSG_SHOWN || m->msg == ASK_MSG_ARM) {
        if (m->source != KUI_SOURCE_PROGRAM)
            return;
        if (m->msg == ASK_MSG_SHOWN && m->value == 1) {
            if (!a->armed && a->arm_timer == 0) {
                int id = kui_timer_start(app, ASK_MSG_ARM, ASKING_ARM_MS, false);
                a->arm_timer = id > 0 ? id : 0;     /* (none: never live - fails closed) */
            }
        } else if (m->msg == ASK_MSG_SHOWN) {
            a->armed = false;
            if (a->arm_timer != 0)
                (void)kui_timer_stop(app, a->arm_timer);
            a->arm_timer = 0;
        } else if (a->arm_timer != 0 && m->value == a->arm_timer) {
            a->arm_timer = 0;                       /* (a stopped timer's: ignored) */
            a->armed = true;
        }
        return;
    }
    /* The answer is the person's alone (agentask.h). */
    if (m->source != KUI_SOURCE_PERSON)
        return;
    switch (m->msg) {
    case ASK_MSG_ALLOW:
        if (a->armed)
            give(app, a, AGENT_ANSWER_ALLOW);
        break;
    case ASK_MSG_DENY:
        if (a->over)
            kui_quit(app, 0);
        else
            give(app, a, AGENT_ANSWER_DENY);
        break;
    case ASK_MSG_CLOSE:
        kui_quit(app, 0);
        break;
    }
}

void asking_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct asking *a = state;
    int32_t w, h;
    kui_frame_points(ui, &w, &h);
    char who[AGENT_NAME_MAX + 64];
    snprintf(who, sizeof who, "The agent \"%s\" asks for a right", a->q.agent_name);
    kui_column(ui, KUI_KEY("asking"), .width = KUI_FIXED(w), .height = KUI_FIXED(h)) {
        kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW, .gap = 10,
                   .pad = { .left = 24, .right = 24, .top = 18, .bottom = 12 }) {
            kui_text(ui, who, KUI_KEY("who"), .width = KUI_GROW, .height = KUI_FIXED(24),
                     .font = KUI_FONT(KUI_F_STRONG), .name = who);
            kui_text(ui, "It acts for you, with only the rights you give it. It wants to:",
                     KUI_KEY("intro"), .width = KUI_GROW, .height = KUI_FIXED(20),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_column(ui, KUI_KEY("what-box"), .width = KUI_GROW, .pad = KUI_EDGES_XY(12, 8),
                       .background = KUI_TOKEN(KUI_C_TRACK), .radius = 6)
                /* A long path wraps whole (up to FILE_PATH_MAX): nothing of
                 * what is granted may be cut off. */
                kui_text(ui, a->what, KUI_KEY("what"), .width = KUI_GROW,
                         .height = KUI_FIXED(strlen(a->what) > ASKING_LONG_TEXT ? 40 + ASKING_LONG_EXTRA : 40),
                         .flags = KUI_WRAP, .name = a->what);
            kui_text(ui, "Its reason, in its own words (not checked by Kovalen):",
                     KUI_KEY("reason-caption"), .width = KUI_GROW, .height = KUI_FIXED(18),
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
            char quoted[AGENT_REASON_MAX + 4];
            snprintf(quoted, sizeof quoted, "\"%s\"", a->q.reason);
            kui_text(ui, quoted, KUI_KEY("reason"), .width = KUI_GROW, .height = KUI_FIXED(40),
                     .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2), .name = quoted);
            kui_text(ui, "For how long", KUI_KEY("for"), .width = KUI_GROW,
                     .height = KUI_FIXED(20), .font = KUI_FONT(KUI_F_STRONG));
            kui_column(ui, KUI_KEY("times"), .width = KUI_GROW, .gap = 2)
                for (int i = 0; i < a->duration_count; i++)
                    kui_radio(ui, a->duration_names[i], KUI_KEY_N("time", (uint64_t)i),
                              .msg = ASK_MSG_DURATION + (uint32_t)i, .checked = i == a->duration,
                              .height = KUI_FIXED(26),
                              .flags = a->over ? KUI_DISABLED : 0);
        }
        if (a->info[0])
            kui_infobar(ui, kui_key("info"), KUI_C_WARNING, a->info, ASK_MSG_CLOSE);
        kui_separator(ui);
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(56), .gap = 8,
                .pad = KUI_EDGES_XY(24, 12), .align_y = KUI_CENTER,
                .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
            kui_text(ui, "You can take it back at any time in Settings.", KUI_KEY("later"),
                     .width = KUI_GROW, .height = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
            if (a->over) {
                kui_button(ui, "Close", KUI_KEY("close"), .msg = ASK_MSG_CLOSE,
                           .width = KUI_FIXED(110), .height = KUI_FIXED(32));
            } else {
                kui_button(ui, "Deny", KUI_KEY("deny"), .msg = ASK_MSG_DENY,
                           .width = KUI_FIXED(110), .height = KUI_FIXED(32));
                kui_button(ui, "Allow", KUI_KEY("allow"), .msg = ASK_MSG_ALLOW,
                           .variant = KUI_BUTTON_PRIMARY, .width = KUI_FIXED(110),
                           .height = KUI_FIXED(32), .flags = a->armed ? 0 : KUI_DISABLED);
            }
        }
    }
}
