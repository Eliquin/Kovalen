/*
 * view.c - the Recorder's window on the toolkit (kui): what it shows
 * (rec_view) and what each control does (rec_update). recorder.h has the
 * picture and the rules; model.c does the work.
 *
 * Every control has a key, so its id is stable for agents and for the
 * self-test (kui_child_id of the keys from kui's root, "kui-root"). The
 * texts that carry the state (the time, the status line, the position)
 * have no .name of their own: the meaning tree names them by what they
 * show, so an agent reads the same words the person sees. The ones only the
 * person may use carry KUI_PERSON_ONLY: Record, Rename and Delete (and
 * the dialogs those open). The meaning tree tells the truth about the
 * state: the status line says "Recording", "Paused", "Waiting for your
 * answer" or "Ready" in words, the time is the frames recorded, and the
 * level meter is a progress bar with a name.
 */
#include "recorder.h"
#include "wm/protocol.h"

#define SIDE_W     260
#define ROW_H      44
#define BUTTON_H   34

static void status_text(const struct recorder *r, char *out, size_t size)
{
    switch (r->state) {
    case REC_RECORDING: snprintf(out, size, "Recording"); return;
    case REC_PAUSED:    snprintf(out, size, "Paused"); return;
    case REC_ASKING:
        snprintf(out, size, "Waiting for your answer: may the Recorder use the microphone?");
        return;
    case REC_IDLE:
        break;
    }
    if (r->playing)
        snprintf(out, size, "Playing %s", r->sound.name);
    else
        snprintf(out, size, "Ready to record");
}

static void list_view(kui_ui *ui, const struct recorder *r);

static void side_view(kui_ui *ui, const struct recorder *r)
{
    kui_column(ui, KUI_KEY("side"), .width = KUI_FIXED(SIDE_W), .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_SIDEBAR), .pad = KUI_EDGES(12), .gap = 8) {
        kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .align_y = KUI_CENTER, .gap = 8) {
            kui_text(ui, "Recordings", KUI_KEY("title"), .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_SUBTITLE));
            kui_button(ui, "Open...", KUI_KEY("open"), .msg = MSG_OPEN, .width = KUI_FIT,
                       .height = KUI_FIXED(30), .tooltip = "Open a WAV file (Ctrl+O)",
                       .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'o'));
        }
        if (r->count == 0) {
            kui_text(ui, r->folder[0] != '\0' ? "No recordings yet. Press Record to make one."
                                              : r->folder_problem,
                     KUI_KEY("empty"), .width = KUI_GROW, .flags = KUI_WRAP,
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        } else {
            list_view(ui, r);
        }
    }
}

static void list_view(kui_ui *ui, const struct recorder *r)
{
    {
        struct kui_range in;
        kui_list(ui, in, KUI_KEY("list"), .name = "Recordings", .count = (uint32_t)r->count,
                 .value = r->chosen, .msg = MSG_LIST, .item_height = ROW_H,
                 .width = KUI_GROW, .height = KUI_GROW,
                 .flags = r->state != REC_IDLE ? KUI_DISABLED : 0) {
            for (uint32_t i = in.first; i < in.first + in.count; i++) {
                const struct rec_item *it = &r->items[i];
                char length[24];
                rec_time_text(it->seconds * RECORDER_RATE, RECORDER_RATE, false, length,
                              sizeof length);
                kui_item(ui, KUI_KEY_N("item", i), .value = (int32_t)i,
                         .checked = (int)i == r->chosen) {
                    kui_row(ui, KUI_KEY("in"), .width = KUI_GROW, .height = KUI_GROW,
                            .pad = KUI_EDGES_XY(8, 0), .align_y = KUI_CENTER, .gap = 8) {
                        kui_text(ui, it->name, KUI_KEY("name"), .width = KUI_GROW);
                        kui_text(ui, length, KUI_KEY("length"), .width = KUI_FIT,
                                 .color = KUI_TOKEN(KUI_C_TEXT_3));
                    }
                }
            }
        }
    }
}

static void record_view(kui_ui *ui, const struct recorder *r)
{
    char time[24], status[120];
    rec_time_text(r->take.frames, RECORDER_RATE, true, time, sizeof time);
    status_text(r, status, sizeof status);
    bool busy = r->state != REC_IDLE;
    kui_column(ui, KUI_KEY("record"), .width = KUI_GROW, .height = KUI_GROW,
               .align_x = KUI_CENTER, .align_y = KUI_CENTER, .gap = 14) {
        kui_text(ui, time, KUI_KEY("time"),
                 .font = KUI_FONT(KUI_F_DISPLAY), .font_size = 44, .text_align = KUI_CENTER,
                 .width = KUI_GROW);
        kui_text(ui, status, KUI_KEY("status"), .text_align = KUI_CENTER,
                 .width = KUI_GROW, .flags = KUI_WRAP,
                 .color = KUI_TOKEN(r->state == REC_RECORDING ? KUI_C_DANGER : KUI_C_TEXT_2));
        kui_progress(ui, KUI_KEY("level"), .name = "Microphone level", .min = 0, .max = 100,
                     .value = r->peak * 100 / 32767, .warn_at = 70, .danger_at = 95,
                     .width = KUI_FIXED(320), .height = KUI_FIXED(8));
        kui_row(ui, KUI_KEY("controls"), .gap = 12, .align_y = KUI_CENTER) {
            const char *rec = r->state == REC_PAUSED ? "Resume" : "Record";
            kui_button(ui, rec, KUI_KEY("rec"), .msg = MSG_RECORD, .variant = KUI_BUTTON_DANGER,
                       .width = KUI_FIXED(120), .height = KUI_FIXED(40),
                       .flags = KUI_PERSON_ONLY |
                                (r->state == REC_RECORDING || r->state == REC_ASKING
                                     ? KUI_DISABLED : 0),
                       .tooltip = "Start recording from the microphone (Ctrl+R)",
                       .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'r'));
            kui_button(ui, "Pause", KUI_KEY("pause"), .msg = MSG_PAUSE,
                       .width = KUI_FIXED(96), .height = KUI_FIXED(40),
                       .flags = r->state == REC_RECORDING || r->playing ? 0 : KUI_DISABLED,
                       .tooltip = "Pause (Ctrl+P)", .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'p'));
            kui_button(ui, "Stop", KUI_KEY("stop"), .msg = MSG_STOP,
                       .width = KUI_FIXED(96), .height = KUI_FIXED(40),
                       .flags = busy || r->playing ? 0 : KUI_DISABLED,
                       .tooltip = "Stop and save the recording (Ctrl+S)",
                       .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 's'));
        }
    }
}

static void player_view(kui_ui *ui, const struct recorder *r)
{
    bool have = r->sound.frames > 0;
    bool listed = r->chosen >= 0 && r->chosen < r->count;
    bool idle = r->state == REC_IDLE;
    uint32_t rate = r->sound.rate != 0 ? r->sound.rate : RECORDER_RATE;
    char at[24], length[24], where[56];
    rec_time_text(r->position, rate, false, at, sizeof at);
    rec_time_text(r->sound.frames, rate, false, length, sizeof length);
    snprintf(where, sizeof where, "%s / %s", at, length);
    kui_column(ui, KUI_KEY("player"), .width = KUI_GROW, .pad = KUI_EDGES(16), .gap = 10,
               .background = KUI_TOKEN(KUI_C_CARD), .radius = 8,
               .border = KUI_TOKEN(KUI_C_CARD_BORDER)) {
        kui_row(ui, KUI_KEY("head"), .width = KUI_GROW, .align_y = KUI_CENTER) {
            kui_text(ui, have ? r->sound.name : "Nothing chosen", KUI_KEY("name"),
                     .width = KUI_GROW,
                     .font = KUI_FONT(KUI_F_STRONG),
                     .color = KUI_TOKEN(have ? KUI_C_TEXT : KUI_C_TEXT_3));
            kui_text(ui, where, KUI_KEY("where"), .width = KUI_FIT,
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
        int32_t tenths = (int32_t)(r->sound.frames * 10 / rate);
        kui_slider(ui, KUI_KEY("seek"), .name = "Position", .msg = MSG_SEEK, .min = 0,
                   .max = tenths > 0 ? tenths : 1,
                   .value = (int32_t)(r->position * 10 / rate), .width = KUI_GROW,
                   .flags = have && idle ? 0 : KUI_DISABLED);
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) {
            kui_button(ui, r->playing ? "Pause" : "Play", KUI_KEY("play"), .msg = MSG_PLAY,
                       .variant = KUI_BUTTON_PRIMARY, .width = KUI_FIXED(96),
                       .height = KUI_FIXED(BUTTON_H),
                       .flags = have && idle ? 0 : KUI_DISABLED,
                       .tooltip = "Play or pause (Space)");
            kui_box(ui, .width = KUI_GROW);
            kui_button(ui, "Rename", KUI_KEY("rename"), .msg = MSG_RENAME, .width = KUI_FIT,
                       .height = KUI_FIXED(BUTTON_H),
                       .flags = KUI_PERSON_ONLY | (listed && idle ? 0 : KUI_DISABLED),
                       .tooltip = "Rename (F2)", .shortcut = KUI_SHORTCUT(0, KUI_KEY_F2));
            kui_button(ui, "Save as...", KUI_KEY("save"), .msg = MSG_SAVE_AS, .width = KUI_FIT,
                       .height = KUI_FIXED(BUTTON_H),
                       .flags = have && idle ? 0 : KUI_DISABLED,
                       .tooltip = "Save a copy somewhere else");
            kui_button(ui, "Delete", KUI_KEY("delete"), .msg = MSG_DELETE, .width = KUI_FIT,
                       .height = KUI_FIXED(BUTTON_H), .variant = KUI_BUTTON_DANGER,
                       .flags = KUI_PERSON_ONLY | (listed && idle ? 0 : KUI_DISABLED),
                       .tooltip = "Delete (Delete)",
                       .shortcut = KUI_SHORTCUT(0, KUI_KEY_DELETE));
        }
    }
}

static void rename_view(kui_ui *ui, const struct recorder *r)
{
    kui_dialog_open(ui, KUI_P(KUI_KEY("rename-dialog"), .msg = MSG_RENAME_CANCEL,
                              .width = KUI_FIXED(380), .height = KUI_FIXED(170),
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 20 },
                              .gap = 8, .flags = KUI_PERSON_ONLY),
                    "Rename recording");
    kui_field(ui, r->rename_text, KUI_KEY("text"), .name = "New name",
              .msg = MSG_RENAME_TEXT, .width = KUI_GROW, .max_length = RECORDER_NAME_MAX - 1);
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .gap = 10, .align_x = KUI_END) {
        kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_RENAME_CANCEL, .width = KUI_FIT,
                   .height = KUI_FIXED(32));
        kui_button(ui, "Rename", KUI_KEY("ok"), .msg = MSG_RENAME_OK,
                   .variant = KUI_BUTTON_PRIMARY, .width = KUI_FIT, .height = KUI_FIXED(32),
                   .flags = rec_name_ok(r->rename_text) ? 0 : KUI_DISABLED);
    }
    kui_close(ui);
}

static void delete_view(kui_ui *ui, const struct recorder *r)
{
    kui_dialog_open(ui, KUI_P(KUI_KEY("delete-dialog"), .msg = MSG_DELETE_CANCEL,
                              .width = KUI_FIXED(380), .height = KUI_FIXED(170),
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 20 },
                              .gap = 8, .flags = KUI_PERSON_ONLY),
                    "Delete recording?");
    char text[RECORDER_NAME_MAX + 64];
    snprintf(text, sizeof text, "\xE2\x80\x9C%s\xE2\x80\x9D will be deleted from the disk.",
             r->chosen >= 0 && r->chosen < r->count ? r->items[r->chosen].name : "");
    kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .gap = 10, .align_x = KUI_END) {
        kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_DELETE_CANCEL, .width = KUI_FIT,
                   .height = KUI_FIXED(32));
        kui_button(ui, "Delete", KUI_KEY("ok"), .msg = MSG_DELETE_OK,
                   .variant = KUI_BUTTON_DANGER, .width = KUI_FIT, .height = KUI_FIXED(32));
    }
    kui_close(ui);
}

void rec_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct recorder *r = state;
    kui_row(ui, KUI_KEY("rec"), .width = KUI_GROW, .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_WINDOW)) {
        side_view(ui, r);
        kui_column(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW,
                   .pad = KUI_EDGES(16), .gap = 12) {
            if (r->notice[0] != '\0')
                kui_infobar(ui, kui_key("notice"), r->notice_error ? KUI_C_DANGER : KUI_C_ACCENT,
                            r->notice, MSG_NOTICE_CLOSE);
            record_view(ui, r);
            player_view(ui, r);
        }
    }
    if (r->renaming)
        rename_view(ui, r);
    if (r->deleting)
        delete_view(ui, r);
}

/* ----------------------------------------------------------------- update -- */

static void chosen(struct recorder *r, const struct kui_msg *m)
{
    int handle = m->value >= 0 && m->value <= INT32_MAX ? (int)m->value : -1;
    int status = m->value < 0 ? (int)m->value : 0;
    if (r->choose_request == 0 || (uint64_t)m->last != r->choose_request) {
        if (handle >= 0)
            handle_close(handle);       /* not one we asked for */
        return;
    }
    char path[FILE_PATH_MAX];
    if (status == 0 && (m->text == NULL || m->text_len == 0 || m->text_len >= sizeof path ||
                        memchr(m->text, '\0', m->text_len) != NULL)) {
        status = -ENAMETOOLONG;
        handle_close(handle);
        handle = -1;
    }
    if (status != 0) {
        r->choose_request = 0;
        if (status != -ECANCELED)
            rec_notice(r, true, "The file chooser failed: %s.", error_name(status));
        return;
    }
    memcpy(path, m->text, m->text_len);
    path[m->text_len] = '\0';
    if (r->choose_mode == WM_CHOOSE_OPEN) {
        r->choose_request = 0;
        int err = rec_load_file(r, handle, path);
        if (err < 0)
            handle_close(handle);       /* on success the sound keeps it */
        if (err == 0)
            r->chosen = -1;             /* not one of the list's */
        else if (err != -EINVAL)
            rec_notice(r, true, "%s can't be opened: %s.", path, error_name(err));
        return;
    }
    /* Save as: the chosen file, byte for byte (nothing converted or
     * lost), into the temporary file we were given, closed, then put in
     * place (or thrown away if writing failed). */
    int err = rec_copy_sound(&r->sound, handle);
    handle_close(handle);
    int finish = r->app != NULL ? kui_save_finish(r->app, r->choose_request, err == 0) : 0;
    if (err < 0 || finish < 0) {
        r->choose_request = 0;
        rec_notice(r, true, "%s couldn't be saved: %s. Nothing was changed.", path,
                   error_name(err < 0 ? err : finish));
        return;
    }
    strlcpy(r->notice, "", sizeof r->notice);
}

static void saved(struct recorder *r, const struct kui_msg *m)
{
    if (r->choose_request == 0 || (uint64_t)m->last != r->choose_request)
        return;
    r->choose_request = 0;
    if (m->value < 0)
        rec_notice(r, true, "The copy couldn't be saved: %s. Nothing was changed.",
                   error_name((int)m->value));
    else
        rec_notice(r, false, "A copy of %s was saved.", r->sound.name);
}

static void ask_chooser(struct recorder *r, kui_app *app, unsigned mode)
{
    if (r->choose_request != 0 || app == NULL)
        return;
    char name[RECORDER_NAME_MAX + 8];
    snprintf(name, sizeof name, "%s.wav", r->sound.name[0] != '\0' ? r->sound.name : "Recording");
    int req = kui_choose(app, MSG_CHOOSER, mode, NULL, mode == WM_CHOOSE_SAVE ? name : NULL,
                         "wav");
    if (req < 0) {
        rec_notice(r, true, req == -ENOSYS ? "There is no desktop to choose a file with."
                                           : "The file chooser can't open: %s.",
                   error_name(req));
        return;
    }
    r->choose_request = (uint32_t)req;
    r->choose_mode = mode;
}

void rec_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct recorder *r = state;
    r->app = app;
    uint64_t now = uptime_ms();
    switch (m->msg) {
    case MSG_RECORD:
        (void)rec_record(r, now);
        break;
    case MSG_PAUSE:
        rec_pause(r);
        break;
    case MSG_STOP:
        (void)rec_stop(r);
        break;
    case MSG_PLAY:
        (void)rec_play(r);
        break;
    case MSG_SEEK: {
        uint32_t rate = r->sound.rate != 0 ? r->sound.rate : RECORDER_RATE;
        if (m->value >= 0)
            rec_seek(r, (size_t)((uint64_t)m->value * rate / 10));
        break;
    }
    case MSG_LIST:
        if (m->value >= 0 && m->value < r->count && (int)m->value != r->chosen)
            (void)rec_choose(r, (int)m->value);
        if (m->what == KUI_WHAT_ACTIVATE && r->chosen == (int)m->value)
            (void)rec_play(r);
        break;
    case MSG_OPEN:
        if (r->state == REC_IDLE)
            ask_chooser(r, app, WM_CHOOSE_OPEN);
        break;
    case MSG_SAVE_AS:
        if (r->state == REC_IDLE && r->sound.frames > 0)
            ask_chooser(r, app, WM_CHOOSE_SAVE);
        break;
    case MSG_CHOOSER:
        if (m->what == KUI_WHAT_CHOSEN)
            chosen(r, m);
        else if (m->what == KUI_WHAT_SAVED)
            saved(r, m);
        break;
    case MSG_RENAME:
        if (r->state == REC_IDLE && r->chosen >= 0 && r->chosen < r->count) {
            strlcpy(r->rename_text, r->items[r->chosen].name, sizeof r->rename_text);
            r->renaming = true;
        }
        break;
    case MSG_RENAME_TEXT: {
        size_t n = m->text_len < sizeof r->rename_text - 1 ? m->text_len
                                                           : sizeof r->rename_text - 1;
        if (m->text != NULL)
            memcpy(r->rename_text, m->text, n);
        r->rename_text[m->text != NULL ? n : 0] = '\0';
        if (m->value != KUI_EDIT_SUBMIT || !rec_name_ok(r->rename_text))
            break;
    }
        /* Enter: as the Rename button */
        /* fall through */
    case MSG_RENAME_OK:
        if (r->renaming && rec_rename(r, r->chosen, r->rename_text) == 0)
            r->renaming = false;
        break;
    case MSG_RENAME_CANCEL:
        r->renaming = false;
        break;
    case MSG_DELETE:
        if (r->state == REC_IDLE && r->chosen >= 0 && r->chosen < r->count)
            r->deleting = true;
        break;
    case MSG_DELETE_OK:
        if (r->deleting)
            (void)rec_delete(r, r->chosen);
        r->deleting = false;
        break;
    case MSG_DELETE_CANCEL:
        r->deleting = false;
        break;
    case MSG_NOTICE_CLOSE:
        r->notice[0] = '\0';
        break;
    case MSG_TICK:
        rec_tick(r, now);
        break;
    case MSG_KEYS:
        if (m->what == KUI_WHAT_KEY && m->value == KUI_KEY_SPACE && m->last == 0 &&
            r->state == REC_IDLE && !r->renaming && !r->deleting)
            (void)rec_play(r);
        break;
    case MSG_CHOICES:
        break;
    case MSG_CLOSE:
        /* The window's X: a recording in progress is stopped and saved
         * first (never lost to a click). */
        (void)rec_stop(r);
        rec_free(r);
        kui_quit(app, 0);
        break;
    }
}
