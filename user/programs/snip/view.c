/*
 * view.c - Snip's window on the toolkit (kui): what it shows (snip_view)
 * and what each control does (snip_update). snip.h has the picture and
 * the rules; model.c the state.
 *
 * Every control has a key (a stable id for agents and the self-test) and
 * a name. New - the button and Ctrl+N - is KUI_PERSON_ONLY, and checked
 * again here: only the person may make the screen freeze.
 */
#include "snip.h"
#include "wm/wm.h"

static const char *const mode_names[3] = { "Rectangle", "Window", "Screen" };
static const char *const delay_names[SNIP_DELAYS] = { "No delay", "3 s", "5 s", "10 s" };

void snip_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct snip *s = state;
    uint32_t off = s->taking ? KUI_DISABLED : 0;
    uint32_t none = s->have ? 0 : KUI_DISABLED;
    kui_command(ui, KUI_KEY("cmd-new"), .name = "New snip", .msg = MSG_NEW,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'n'), .flags = KUI_PERSON_ONLY | off);
    kui_command(ui, KUI_KEY("cmd-copy"), .name = "Copy", .msg = MSG_COPY,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'c'), .flags = none);
    kui_command(ui, KUI_KEY("cmd-save"), .name = "Save", .msg = MSG_SAVE,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 's'), .flags = none);
    kui_column(ui, KUI_KEY("snip"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_toolbar(ui, KUI_KEY("tools")) {
            kui_button(ui, "New", KUI_KEY("new"), .variant = KUI_BUTTON_PRIMARY,
                       .msg = MSG_NEW, .flags = KUI_PERSON_ONLY | off,
                       .name = "New snip", .tooltip = "Take a snip (Ctrl+N; Super+Shift+S "
                                                      "anywhere)");
            kui_segmented(ui, .key = kui_key("mode"), .name = "Snip mode") {
                for (uint32_t i = 0; i < 3; i++)
                    kui_segment(ui, mode_names[i], KUI_KEY_N("m", (uint64_t)i),
                                .checked = i == s->mode, .msg = MSG_MODE + i, .flags = off);
            }
            kui_segmented(ui, .key = kui_key("delay"), .name = "Delay") {
                for (uint32_t i = 0; i < SNIP_DELAYS; i++)
                    kui_segment(ui, delay_names[i], KUI_KEY_N("d", (uint64_t)i),
                                .checked = i == s->delay, .msg = MSG_DELAY + i, .flags = off);
            }
            kui_box(ui, .width = KUI_GROW);
            kui_button(ui, "Copy", KUI_KEY("copy"), .variant = KUI_BUTTON_FLAT,
                       .msg = MSG_COPY, .flags = none, .tooltip = "Copy the snip (Ctrl+C)");
            kui_button(ui, "Save", KUI_KEY("save"), .variant = KUI_BUTTON_FLAT,
                       .msg = MSG_SAVE, .flags = none,
                       .tooltip = "Save the snip as a PNG file (Ctrl+S)");
        }
        kui_toolbar_line(ui);
        kui_column(ui, KUI_KEY("picture"), .width = KUI_GROW, .height = KUI_GROW,
                   .background = KUI_TOKEN(KUI_C_SIDEBAR), .pad = KUI_EDGES(16),
                   .align_x = KUI_CENTER, .align_y = KUI_CENTER, .gap = 8) {
            if (s->have) {
                char name[64];
                snprintf(name, sizeof name, "The snip, %d by %d pixels",
                         (int)s->picture.width, (int)s->picture.height);
                kui_image(ui, KUI_KEY("image"), .image = &s->picture,
                          .image_version = s->version, .width = KUI_GROW,
                          .height = KUI_GROW, .name = name,
                          /* its own size at most: smaller when the window is */
                          .max_width = (uint16_t)s->picture.width,
                          .max_height = (uint16_t)s->picture.height);
            } else {
                kui_text(ui, "Press New, or Super+Shift+S anywhere, to take a snip.",
                         KUI_KEY("empty"), .color = KUI_TOKEN(KUI_C_TEXT_2));
                kui_text(ui, "A snip is copied at once; Save keeps it as a PNG file.",
                         KUI_KEY("empty-2"), .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
        }
        char status[160];
        snip_status(s, status, sizeof status);
        kui_statusbar(ui, KUI_KEY("status")) {
            kui_text(ui, status, KUI_KEY("state"), .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_box(ui, .width = KUI_GROW);
            if (s->notice[0])
                kui_text(ui, s->notice, KUI_KEY("notice"), .font = KUI_FONT(KUI_F_CAPTION),
                         .color = s->notice_bad ? KUI_TOKEN(KUI_C_WARNING)
                                                : KUI_TOKEN(KUI_C_TEXT_2));
        }
    }
}

/* ----------------------------------------------------------------- Save -- */

static void ask_save(struct snip *s, kui_app *app)
{
    if (s->choose_request != 0 || app == NULL || !s->have)
        return;
    int req = kui_choose(app, MSG_CHOOSER, WM_CHOOSE_SAVE, NULL, "Snip.png", "png");
    if (req < 0) {
        snip_notice(s, true, req == -ENOSYS ? "There is no desktop to save with."
                                            : "The Save dialog can't open: %s.",
                    error_name(req));
        return;
    }
    s->choose_request = (uint32_t)req;
}

static void base_name(const char *path, size_t length, char *out, size_t size)
{
    size_t start = length;
    while (start > 0 && path[start - 1] != '/')
        start--;
    size_t n = length - start < size - 1 ? length - start : size - 1;
    memcpy(out, path + start, n);
    out[n] = '\0';
}

static void chosen(struct snip *s, kui_app *app, const struct kui_msg *m)
{
    int handle = m->value >= 0 && m->value <= INT32_MAX ? (int)m->value : -1;
    if (s->choose_request == 0 || (uint64_t)m->last != s->choose_request) {
        if (handle >= 0)
            handle_close(handle);       /* not one we asked for */
        return;
    }
    if (m->value < 0) {
        s->choose_request = 0;
        if (m->value != -ECANCELED)
            snip_notice(s, true, "The Save dialog failed: %s.", error_name((int)m->value));
        return;
    }
    if (m->text != NULL && m->text_len > 0 && memchr(m->text, '\0', m->text_len) == NULL)
        base_name(m->text, m->text_len, s->saved_name, sizeof s->saved_name);
    else
        strlcpy(s->saved_name, "the file", sizeof s->saved_name);
    int err = snip_write_png(s, handle);
    handle_close(handle);
    int finish = app != NULL ? kui_save_finish(app, s->choose_request, err == 0) : 0;
    if (err < 0 || finish < 0) {
        s->choose_request = 0;
        snip_notice(s, true, "Not saved: %s. Nothing was changed.",
                    error_name(err < 0 ? err : finish));
    }
}

static void saved(struct snip *s, const struct kui_msg *m)
{
    if (s->choose_request == 0 || (uint64_t)m->last != s->choose_request)
        return;
    s->choose_request = 0;
    if (m->value < 0) {
        snip_notice(s, true, "Not saved: %s. Nothing was changed.", error_name((int)m->value));
        return;
    }
    s->saved = true;
    snip_notice(s, false, "Saved.");
}

/* The answer came (or the ask failed): its time-out is over. */
static void stop_waiting(struct snip *s, kui_app *app)
{
    if (s->wait_timer > 0 && app != NULL)
        (void)kui_timer_stop(app, s->wait_timer);
    s->wait_timer = 0;
}

/* --------------------------------------------------------------- update -- */

void snip_update(kui_app *app, void *state, const struct kui_msg *msg, void *user)
{
    (void)user;
    struct snip *s = state;
    s->app = app;
    uint32_t id = msg->msg;
    if (id == MSG_NEW || id == MSG_SUMMON) {
        /* New, Ctrl+N, or Super+Shift+S while running (the desktop's
         * summon, which kui marks as the person's): the person's alone */
        if (msg->source == KUI_SOURCE_PERSON && snip_ask(s) == 0 && app != NULL) {
            /* Audit 17 L3: the answer is waited for, not for ever. */
            if (s->wait_timer > 0)
                (void)kui_timer_stop(app, s->wait_timer);
            int t = kui_timer_start(app, MSG_WAIT,
                                    (snip_delays[s->delay] + SNIP_ANSWER_WAIT_S) * 1000u, false);
            s->wait_timer = t > 0 ? t : 0;
        }
    } else if (id >= MSG_MODE && id < MSG_MODE + 3) {
        if (!s->taking)
            snip_set_mode(s, id - MSG_MODE);
    } else if (id >= MSG_DELAY && id < MSG_DELAY + SNIP_DELAYS) {
        if (!s->taking)
            snip_set_delay(s, id - MSG_DELAY);
    } else if (id == MSG_COPY) {
        snip_copy_notice(s, snip_copy(s));
    } else if (id == MSG_SAVE) {
        ask_save(s, app);
    } else if (id == MSG_CHOOSER) {
        if (msg->what == KUI_WHAT_CHOSEN)
            chosen(s, app, msg);
        else if (msg->what == KUI_WHAT_SAVED)
            saved(s, msg);
    } else if (id == MSG_SNIP) {
        if (msg->source == KUI_SOURCE_PROGRAM && msg->what == KUI_WHAT_SNIP &&
            msg->raw != NULL && msg->raw_size == sizeof(struct wm_snip_info)) {
            const struct wm_snip_info *i = msg->raw;
            stop_waiting(s, app);
            snip_answer(s, i->result, i->pixels, i->width, i->height, i->text);
            if (i->result == WM_SNIP_OK && app != NULL)
                (void)kui_bring_to_front(app);
        } else if (msg->source == KUI_SOURCE_PROGRAM && msg->what == KUI_WHAT_SNIP &&
                   msg->raw == NULL && msg->value < 0 && msg->value >= INT32_MIN) {
            /* kui couldn't send the ask at all (audit 17 L3) */
            stop_waiting(s, app);
            snip_unsent(s, (int)msg->value);
        }
    } else if (id == MSG_WAIT) {
        /* the timer's alone (a control never sends it), and only the
         * current one: an old timer's late message is nothing */
        if (msg->source == KUI_SOURCE_PROGRAM && s->wait_timer > 0 &&
            msg->value == s->wait_timer) {
            s->wait_timer = 0;
            snip_timed_out(s);
        }
    }
}
