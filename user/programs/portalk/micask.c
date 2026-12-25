/*
 * micask.c - the window where a person answers a program's request to
 * record or to use the camera (micask.h says what and why).
 */
#include "micask.h"

void micask_init(struct micask *m, const struct audio_mic_question *q)
{
    int (*answer)(uint32_t, unsigned) = m->answer;
    bool camera = m->camera;
    const struct app_catalog *catalog = m->catalog;
    memset(m, 0, sizeof *m);
    m->answer = answer;
    m->camera = camera;
    m->catalog = catalog;
    m->q = *q;
    /* The kernel's copy: still, never trust a string to be ended. */
    m->q.subject[sizeof m->q.subject - 1] = '\0';
    m->q.program[sizeof m->q.program - 1] = '\0';
    /* The headline names what the kernel verified - the subject - never
     * the program's own name (q.program: argv[0], which whoever started
     * it chose, so it could claim to be anything): as the Applications
     * list does - a system program's title, an installed app's title
     * unless it is a built-in app's or another app's, else the installed
     * name (app_catalog_subject_name; the owner's option B, K670). The
     * verified line below still says which installed app it is. */
    const char *s = m->q.subject;
    app_catalog_subject_name(m->catalog, s, m->name, sizeof m->name);
    snprintf(m->who, sizeof m->who, "\"%s\" wants to use the %s", m->name,
             camera ? "camera" : "microphone");
    if (strncmp(s, "app:", 4) == 0)
        snprintf(m->kind, sizeof m->kind, "The installed app \"%s\"", s + 4);
    else if (strncmp(s, "bin:", 4) == 0)
        snprintf(m->kind, sizeof m->kind, "The system program \"%s\"", s + 4);
    else if (strncmp(s, "path:", 5) == 0)
        snprintf(m->kind, sizeof m->kind, "The program %s", s + 5);
    else
        snprintf(m->kind, sizeof m->kind, "%s", s);
}

static void give(kui_app *app, struct micask *m, unsigned how)
{
    if (m->over)
        return;
    int r = m->answer != NULL ? m->answer(m->q.id, how) : -ENOSYS;
    m->result = r;
    m->over = true;
    if (r >= 0) {
        kui_quit(app, how == AUDIO_MIC_ALLOW ? 1 : 0);
        return;
    }
    if (r == -ENOENT)
        snprintf(m->info, sizeof m->info, "This question has ended already (its time ran out). "
                 "Nothing was changed.");
    else if (r == -ENOSPC)
        snprintf(m->info, sizeof m->info, "Kovalen remembers 64 answers at most: remove some in "
                 "Settings > Privacy > %s. Nothing was changed.",
                 m->camera ? "Camera" : "Microphone");
    else
        snprintf(m->info, sizeof m->info, "The answer couldn't be given: %s. Nothing was changed.",
                 error_name(r));
}

void micask_update(kui_app *app, void *state, const struct kui_msg *msg, void *user)
{
    (void)user;
    struct micask *m = state;
    /* The window in front, and the timer: ours alone (source PROGRAM). */
    if (msg->msg == MIC_MSG_SHOWN || msg->msg == MIC_MSG_ARM) {
        if (msg->source != KUI_SOURCE_PROGRAM)
            return;
        if (msg->msg == MIC_MSG_SHOWN && msg->value == 1) {
            if (!m->armed && m->arm_timer == 0) {
                int id = kui_timer_start(app, MIC_MSG_ARM, MICASK_ARM_MS, false);
                m->arm_timer = id > 0 ? id : 0;     /* none: never live - fails closed */
            }
        } else if (msg->msg == MIC_MSG_SHOWN) {
            m->armed = false;
            if (m->arm_timer != 0)
                (void)kui_timer_stop(app, m->arm_timer);
            m->arm_timer = 0;
        } else if (m->arm_timer != 0 && msg->value == m->arm_timer) {
            m->arm_timer = 0;
            m->armed = true;
        }
        return;
    }
    if (msg->source != KUI_SOURCE_PERSON)
        return;                         /* the person's answer alone */
    switch (msg->msg) {
    case MIC_MSG_ALLOW:
        if (m->armed)
            give(app, m, AUDIO_MIC_ALLOW);
        break;
    case MIC_MSG_DENY:
        give(app, m, AUDIO_MIC_DENY);
        break;
    case MIC_MSG_LATER:
        if (m->over)
            kui_quit(app, 0);
        else
            give(app, m, AUDIO_MIC_NOT_NOW);
        break;
    case MIC_MSG_CLOSE:
        kui_quit(app, 0);
        break;
    }
}

void micask_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct micask *m = state;
    int32_t w, h;
    kui_frame_points(ui, &w, &h);
    kui_column(ui, KUI_KEY("micask"), .width = KUI_FIXED(w), .height = KUI_FIXED(h)) {
        kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW, .gap = 10,
                   .pad = { .left = 24, .right = 24, .top = 18, .bottom = 12 }) {
            kui_text(ui, m->who, KUI_KEY("who"), .width = KUI_GROW, .height = KUI_FIXED(24),
                     .font = KUI_FONT(KUI_F_STRONG), .name = m->who);
            kui_text(ui, m->camera
                         ? "It will see what the camera sees while it has it on, and the "
                           "camera's light comes on. The indicator at the top of the screen "
                           "shows whenever it does, and turns the camera off with one click."
                         : "It will hear what the microphone picks up while it records. The "
                           "indicator at the top of the screen shows whenever it does, and "
                           "stops it with one click.",
                     KUI_KEY("intro"), .width = KUI_GROW, .height = KUI_FIXED(60),
                     .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_column(ui, KUI_KEY("what-box"), .width = KUI_GROW, .pad = KUI_EDGES_XY(12, 8),
                       .background = KUI_TOKEN(KUI_C_TRACK), .radius = 6)
                kui_text(ui, m->kind, KUI_KEY("subject"), .width = KUI_GROW,
                         .height = KUI_FIXED(22), .name = m->kind);
            kui_text(ui, "Your answer is remembered for this program and your account only.",
                     KUI_KEY("remembered"), .width = KUI_GROW, .height = KUI_FIXED(20),
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        if (m->info[0])
            kui_infobar(ui, kui_key("info"), KUI_C_WARNING, m->info, MIC_MSG_CLOSE);
        kui_separator(ui);
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(56), .gap = 8,
                .pad = KUI_EDGES_XY(24, 12), .align_y = KUI_CENTER,
                .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
            kui_text(ui, m->camera ? "Change it in Settings > Camera."
                                   : "Change it in Settings > Microphone.", KUI_KEY("later"),
                     .width = KUI_GROW, .height = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
            if (m->over) {
                kui_button(ui, "Close", KUI_KEY("close"), .msg = MIC_MSG_CLOSE,
                           .width = KUI_FIXED(110), .height = KUI_FIXED(32));
            } else {
                kui_button(ui, "Don't allow", KUI_KEY("deny"), .msg = MIC_MSG_DENY,
                           .width = KUI_FIXED(110), .height = KUI_FIXED(32));
                kui_button(ui, "Allow", KUI_KEY("allow"), .msg = MIC_MSG_ALLOW,
                           .variant = KUI_BUTTON_PRIMARY, .width = KUI_FIXED(110),
                           .height = KUI_FIXED(32), .flags = m->armed ? 0 : KUI_DISABLED);
            }
        }
    }
}

void micask_window_title(const struct micask *m, char *out, size_t size)
{
    /* The verified subject's name, as the headline's - never q.program
     * (argv[0], which whoever started the program chose; K670 review). */
    snprintf(out, size, "%s - %s", m->camera ? "Camera" : "Microphone", m->name);
}
