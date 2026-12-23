/*
 * app.c - Contacts' window (app.h): the view, the update, and the two
 * tasks (reading the file, saving it). Only kui and the model: the same
 * file runs in the window on Kovalen and headless under the build
 * machine's sanitizers (tests/host/contacts_test.c).
 */
#include "app.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIST_WIDTH  260
#define ITEM_HEIGHT 48
#define FIELD_H     32

void contacts_app_init(struct contacts_app *a, const char *path)
{
    memset(a, 0, sizeof *a);
    snprintf(a->path, sizeof a->path, "%s", path);
    a->phase = PHASE_LOADING;
    a->chosen = -1;
    a->chosen_row = -1;
    a->editing = -1;
    contacts_init(&a->list);
    contacts_init(&a->load.result);
}

void contacts_app_free(struct contacts_app *a)
{
    contacts_free(&a->list);
    contacts_free(&a->load.result);
    free(a->shown);
    free(a->save.data);
    a->shown = NULL;
    a->save.data = NULL;
}

/* ------------------------------------------------------------ the list -- */

/* Who matches the query now, and where the chosen one is among them. The
 * room for `shown` is CONTACTS_MAX, taken once the file is read. */
static void refilter(struct contacts_app *a)
{
    a->shown_count = 0;
    a->chosen_row = -1;
    if (a->shown == NULL)
        return;
    for (uint32_t i = 0; i < a->list.count; i++) {
        if (!contacts_match(&a->list.items[i], a->query))
            continue;
        if ((int32_t)i == a->chosen)
            a->chosen_row = (int32_t)a->shown_count;
        a->shown[a->shown_count++] = i;
    }
    if (a->chosen_row < 0)
        a->chosen = -1;                 /* found away: nothing chosen */
}

static void set_status(struct contacts_app *a, bool bad, const char *format, const char *name,
                       const struct kui_msg *m)
{
    snprintf(a->status, sizeof a->status, format, name);
    if (m != NULL && m->source == KUI_SOURCE_AGENT) {
        size_t n = strlen(a->status);
        snprintf(a->status + n, sizeof a->status - n, " (by an agent)");
    }
    a->status_bad = bad;
}

/* ------------------------------------------------------------ the tasks -- */

static int64_t load_work(void *data, const kui_task *task)
{
    struct contacts_job *j = data;
    char *text = NULL;
    size_t length = 0;
    int r = contacts_store_read(j->path, &text, &length);
    if (r < 0)
        return r;
    if (kui_task_cancelled(task)) {
        free(text);
        return -ECANCELED;
    }
    r = contacts_parse(text, length, &j->result, &j->bad_line);
    free(text);
    return r < 0 ? r : (int64_t)j->result.count;
}

static int64_t save_work(void *data, const kui_task *task)
{
    (void)task;                         /* a save is never cut short */
    struct contacts_job *j = data;
    return contacts_store_save(j->path, j->data, j->length);
}

int contacts_setup(kui_app *app, void *user)
{
    struct contacts_app *a = user;
    snprintf(a->load.path, sizeof a->load.path, "%s", a->path);
    int id = kui_task_start(app, MSG_LOADED, load_work, &a->load);
    return id < 0 ? id : 0;
}

/* Save the list as it is now; one save at a time, the latest last. */
static void save(kui_app *app, struct contacts_app *a)
{
    if (a->phase != PHASE_READY)
        return;
    if (a->saving) {
        a->save_again = true;
        return;
    }
    char *text = NULL;
    size_t length = 0;
    int r = contacts_format(&a->list, &text, &length);
    if (r == 0) {
        snprintf(a->save.path, sizeof a->save.path, "%s", a->path);
        a->save.data = text;
        a->save.length = length;
        r = kui_task_start(app, MSG_SAVED, save_work, &a->save);
        if (r > 0) {
            a->saving = true;
            return;
        }
        free(text);
        a->save.data = NULL;
    }
    a->save_failed = true;
    set_status(a, true, "Not saved: %s. Your next change tries again.",
               r == -ENOMEM ? "out of memory" : "too much work at once", NULL);
}

static void loaded(struct contacts_app *a, const struct kui_msg *m)
{
    if (m->value >= 0 || m->value == -ENOENT) {
        a->shown = malloc(CONTACTS_MAX * sizeof *a->shown);
        if (a->shown == NULL) {
            contacts_free(&a->load.result);
            a->phase = PHASE_BROKEN;
            snprintf(a->broken, sizeof a->broken, "There isn't the memory to show your contacts.");
            return;
        }
        contacts_free(&a->list);
        a->list = a->load.result;       /* the list moves to the window */
        contacts_init(&a->load.result);
        a->phase = PHASE_READY;
        refilter(a);
        return;
    }
    a->phase = PHASE_BROKEN;
    if (m->value == -EINVAL)
        snprintf(a->broken, sizeof a->broken,
                 "Line %u of %s isn't a contact Contacts can read. The file is left as it is, "
                 "and nothing is saved over it.", a->load.bad_line, a->path);
    else if (m->value == -E2BIG)
        snprintf(a->broken, sizeof a->broken,
                 "%s is bigger than Contacts can hold (%u people, %u MiB). It is left as it is.",
                 a->path, CONTACTS_MAX, CONTACTS_FILE_MAX >> 20);
    else
        snprintf(a->broken, sizeof a->broken, "%s can't be read (error %d). It is left as it is.",
                 a->path, (int)-m->value);
}

static void saved(kui_app *app, struct contacts_app *a, const struct kui_msg *m)
{
    free(a->save.data);
    a->save.data = NULL;
    a->saving = false;
    a->save_failed = m->value < 0;
    if (m->value < 0)
        snprintf(a->status, sizeof a->status,
                 "Not saved (error %d). Your next change tries again.", (int)-m->value);
    a->status_bad = m->value < 0;
    if (a->save_again) {
        a->save_again = false;
        save(app, a);
        return;
    }
    if (a->quit_after_save) {
        if (a->save_failed) {
            a->quit_after_save = false;
            a->dialog = DLG_UNSAVED;
            a->generation++;
        } else {
            kui_quit(app, 0);
        }
    }
}

/* ------------------------------------------------------------ dialogs -- */

static void open_editor(struct contacts_app *a, int32_t index)
{
    a->dialog = DLG_EDIT;
    a->generation++;
    a->editing = index;
    a->problem[0] = '\0';
    if (index >= 0)
        a->draft = a->list.items[index];
    else
        memset(&a->draft, 0, sizeof a->draft);
}

static void copy_field(char *out, const struct kui_msg *m)
{
    size_t n = m->text_len < CONTACT_FIELD_MAX ? m->text_len : CONTACT_FIELD_MAX;
    if (m->text != NULL)
        memcpy(out, m->text, n);
    out[n] = '\0';
}

static void keep_draft(kui_app *app, struct contacts_app *a, const struct kui_msg *m)
{
    const char *why = contacts_problem(&a->draft);
    if (why != NULL) {
        char first = why[0] >= 'a' && why[0] <= 'z' ? (char)(why[0] - 'a' + 'A') : why[0];
        snprintf(a->problem, sizeof a->problem, "%c%s.", first, why + 1);
        return;
    }
    uint32_t at = 0;
    bool fresh = a->editing < 0;
    int r = contacts_put(&a->list, &a->draft, a->editing, &at);
    if (r == -E2BIG) {
        snprintf(a->problem, sizeof a->problem, "Contacts holds at most %u people.", CONTACTS_MAX);
        return;
    }
    if (r < 0) {
        snprintf(a->problem, sizeof a->problem, "That can't be kept now (error %d).", -r);
        return;
    }
    a->dialog = DLG_NONE;
    a->chosen = (int32_t)at;
    a->query[0] = '\0';                 /* so the one just kept is in sight */
    refilter(a);
    set_status(a, false, fresh ? "Added %s" : "Changed %s", a->list.items[at].name, m);
    save(app, a);
}

static void delete_chosen(kui_app *app, struct contacts_app *a, const struct kui_msg *m)
{
    if (a->chosen < 0)
        return;
    char name[CONTACT_FIELD_MAX + 1];
    memcpy(name, a->list.items[a->chosen].name, sizeof name);
    if (contacts_remove(&a->list, (uint32_t)a->chosen) < 0)
        return;
    a->dialog = DLG_NONE;
    a->chosen = -1;
    refilter(a);
    set_status(a, false, "Deleted %s", name, m);
    save(app, a);
}

/* ------------------------------------------------------------- update -- */

void contacts_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct contacts_app *a = state;
    switch (m->msg) {
    case MSG_LOADED:
        loaded(a, m);
        return;
    case MSG_SAVED:
        saved(app, a, m);
        return;
    case MSG_CLOSE:
        if (a->saving || a->save_again)
            a->quit_after_save = true;  /* the save finishes first */
        else if (a->save_failed && a->dialog != DLG_UNSAVED) {
            a->dialog = DLG_UNSAVED;
            a->generation++;
        } else
            kui_quit(app, 0);
        return;
    case MSG_DLG_CLOSE_ANYWAY:
        kui_quit(app, 0);
        return;
    }
    if (a->phase != PHASE_READY)
        return;
    /* behind an open dialog the window holds still: a choice or a find
     * there (an agent can try one) must not change what the dialog is
     * about - which contact Delete removes, say */
    if (a->dialog != DLG_NONE && (m->msg == MSG_FIND || m->msg == MSG_CHOOSE))
        return;
    switch (m->msg) {
    case MSG_FIND:
        copy_field(a->query, m);        /* CONTACTS_QUERY_MAX < CONTACT_FIELD_MAX */
        a->query[CONTACTS_QUERY_MAX] = '\0';
        refilter(a);
        break;
    case MSG_CHOOSE:
        if (m->value >= 0 && (uint64_t)m->value < a->shown_count) {
            a->chosen = (int32_t)a->shown[m->value];
            a->chosen_row = (int32_t)m->value;
            if (m->what == KUI_WHAT_ACTIVATE)
                open_editor(a, a->chosen);
        }
        break;
    case MSG_NEW:
        if (a->dialog == DLG_NONE)
            open_editor(a, -1);
        break;
    case MSG_EDIT:
        if (a->dialog == DLG_NONE && a->chosen >= 0)
            open_editor(a, a->chosen);
        break;
    case MSG_DELETE:
        if (a->dialog == DLG_NONE && a->chosen >= 0) {
            a->dialog = DLG_DELETE;
            a->generation++;
        }
        break;
    case MSG_DLG_NAME:
    case MSG_DLG_PHONE:
    case MSG_DLG_EMAIL:
        if (a->dialog != DLG_EDIT)
            break;
        copy_field(m->msg == MSG_DLG_NAME ? a->draft.name
                   : m->msg == MSG_DLG_PHONE ? a->draft.phone : a->draft.email, m);
        a->problem[0] = '\0';
        if (m->value == KUI_EDIT_SUBMIT)
            keep_draft(app, a, m);
        break;
    case MSG_DLG_SAVE:
        if (a->dialog == DLG_EDIT)
            keep_draft(app, a, m);
        break;
    case MSG_DLG_DELETE:
        if (a->dialog == DLG_DELETE)
            delete_chosen(app, a, m);
        break;
    case MSG_DLG:                       /* Esc, or a click outside it */
        if (m->what != KUI_WHAT_CLOSE)
            break;
        /* fall through */
    case MSG_DLG_CANCEL:
        a->dialog = DLG_NONE;
        break;
    }
}

/* --------------------------------------------------------------- view -- */

static void field_row(kui_ui *ui, const char *key, const char *label, const char *text,
                      uint32_t msg)
{
    kui_column(ui, .key = kui_key(key), .width = KUI_GROW, .height = KUI_FIXED(58)) {
        kui_text(ui, label, KUI_KEY("label"), .width = KUI_GROW, .height = KUI_FIXED(20),
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_field(ui, text, KUI_KEY("box"), .msg = msg, .max_length = CONTACT_FIELD_MAX,
                  .width = KUI_GROW, .height = KUI_FIXED(FIELD_H), .name = label);
    }
}

static void dialog_buttons(kui_ui *ui, const char *yes, uint32_t yes_msg, int variant,
                           uint32_t yes_flags)
{
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 8) {
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_DLG_CANCEL, .width = KUI_FIXED(96));
        kui_button(ui, yes, KUI_KEY("yes"), .msg = yes_msg, .variant = variant,
                   .width = KUI_FIXED(120), .flags = yes_flags);
    }
}

static void view_dialog(kui_ui *ui, const struct contacts_app *a)
{
    if (a->dialog == DLG_NONE)
        return;
    const char *title = a->dialog == DLG_EDIT ? (a->editing < 0 ? "New contact" : "Edit contact")
                        : a->dialog == DLG_DELETE ? "Delete contact" : "Not saved";
    int32_t h = a->dialog == DLG_EDIT ? 18 + 20 + 12 + 3 * 58 + (a->problem[0] ? 28 : 0) + 24 + 32 + 24
                                      : 18 + 20 + 12 + 60 + 32 + 24;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", a->generation), .msg = MSG_DLG,
                              .width = KUI_FIXED(420), .height = KUI_FIXED(h),
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    title);
    kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW) {
        if (a->dialog == DLG_EDIT) {
            field_row(ui, "name", "Name", a->draft.name, MSG_DLG_NAME);
            field_row(ui, "phone", "Phone", a->draft.phone, MSG_DLG_PHONE);
            field_row(ui, "email", "E-mail", a->draft.email, MSG_DLG_EMAIL);
            if (a->problem[0])
                kui_text(ui, a->problem, KUI_KEY("problem"), .width = KUI_GROW,
                         .height = KUI_FIXED(28), .color = KUI_TOKEN(KUI_C_DANGER));
            dialog_buttons(ui, "Save", MSG_DLG_SAVE, KUI_BUTTON_PRIMARY,
                           a->draft.name[0] ? 0 : KUI_DISABLED);
        } else if (a->dialog == DLG_DELETE) {
            kui_textf(ui, KUI_P(KUI_KEY("body"), .width = KUI_GROW, .height = KUI_FIXED(60),
                                .flags = KUI_WRAP),
                      "Delete %s? This can't be undone.",
                      a->chosen >= 0 ? a->list.items[a->chosen].name : "");
            /* deleting is the person's alone: an agent's press is refused */
            dialog_buttons(ui, "Delete", MSG_DLG_DELETE, KUI_BUTTON_DANGER, KUI_PERSON_ONLY);
        } else {
            kui_text(ui, "Your last change couldn't be saved. Close Contacts anyway?",
                     KUI_KEY("body"), .width = KUI_GROW, .height = KUI_FIXED(60),
                     .flags = KUI_WRAP);
            dialog_buttons(ui, "Close anyway", MSG_DLG_CLOSE_ANYWAY, KUI_BUTTON_DANGER,
                           KUI_PERSON_ONLY);
        }
    }
    kui_close(ui);
}

static void view_person(kui_ui *ui, const struct contact *x);

static void view_details(kui_ui *ui, const struct contacts_app *a)
{
    kui_card(ui, KUI_KEY("card"), .width = KUI_GROW, .height = KUI_GROW, .gap = 6) {
        if (a->chosen < 0)
            kui_empty(ui, "No one chosen", "Choose a contact to see it here.", KUI_KEY("none"),
                      .mark = KUI_MARK_SEARCH);
        else
            view_person(ui, &a->list.items[a->chosen]);
    }
}

static void view_person(kui_ui *ui, const struct contact *x)
{
    kui_text(ui, x->name, KUI_KEY("name"), .width = KUI_GROW, .font = KUI_FONT(KUI_F_TITLE));
    kui_box(ui, .height = KUI_FIXED(6));
    static const char *const labels[2] = { "Phone", "E-mail" };
    const char *values[2] = { x->phone, x->email };
    for (int i = 0; i < 2; i++) {
        kui_text(ui, labels[i], .key = kui_key_n("label", (uint64_t)i), .width = KUI_GROW,
                 .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_text(ui, values[i][0] ? values[i] : "None", .key = kui_key_n("value", (uint64_t)i),
                 .width = KUI_GROW, .flags = KUI_WRAP,
                 .color = KUI_TOKEN(values[i][0] ? KUI_C_TEXT : KUI_C_TEXT_3));
    }
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("actions"), .width = KUI_GROW, .gap = 8) {
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, "Edit", KUI_KEY("edit"), .msg = MSG_EDIT, .width = KUI_FIXED(96),
                   .tooltip = "Change this contact (Enter in the list)");
        /* deleting is the person's alone: an agent's press is refused */
        kui_button(ui, "Delete", KUI_KEY("delete"), .msg = MSG_DELETE,
                   .variant = KUI_BUTTON_DANGER, .width = KUI_FIXED(96),
                   .flags = KUI_PERSON_ONLY, .tooltip = "Delete this contact (Del)");
    }
}

static void view_list(kui_ui *ui, const struct contacts_app *a)
{
    if (a->shown_count == 0) {
        kui_column(ui, KUI_KEY("list"), .width = KUI_FIXED(LIST_WIDTH), .height = KUI_GROW)
            kui_empty(ui, "No one matches", "Try fewer letters.", KUI_KEY("empty"),
                      .mark = KUI_MARK_SEARCH);
        return;
    }
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("list"), .count = a->shown_count, .value = a->chosen_row,
             .msg = MSG_CHOOSE, .width = KUI_FIXED(LIST_WIDTH), .height = KUI_GROW,
             .item_height = ITEM_HEIGHT, .name = "Contacts") {
        for (uint32_t k = 0; k < in.count; k++) {
            uint32_t row = in.first + k;
            const struct contact *x = &a->list.items[a->shown[row]];
            kui_item(ui, KUI_KEY_N("item", row), .value = (int32_t)row,
                     .checked = (int32_t)row == a->chosen_row, .pad = { .left = 12, .right = 8 },
                     .align_y = KUI_CENTER) {
                kui_column(ui, KUI_KEY("lines"), .width = KUI_GROW) {
                    kui_text(ui, x->name, KUI_KEY("name"), .width = KUI_GROW);
                    kui_text(ui, x->phone[0] ? x->phone : x->email, KUI_KEY("more"),
                             .width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                             .color = KUI_TOKEN(KUI_C_TEXT_2));
                }
            }
        }
    }
}

void contacts_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct contacts_app *a = state;
    bool ready = a->phase == PHASE_READY;
    kui_column(ui, KUI_KEY("contacts"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_command(ui, KUI_KEY("delete-chosen"), .name = "Delete the chosen contact",
                    .msg = MSG_DELETE, .shortcut = KUI_SHORTCUT(0, KUI_KEY_DELETE),
                    .flags = KUI_PERSON_ONLY | (ready && a->chosen >= 0 ? 0 : KUI_DISABLED));
        kui_toolbar(ui, KUI_KEY("bar")) {
            kui_field(ui, a->query, KUI_KEY("find"), .msg = MSG_FIND, .width = KUI_GROW,
                      .height = KUI_FIXED(FIELD_H), .max_length = CONTACTS_QUERY_MAX,
                      .placeholder = "Find a contact", .name = "Find",
                      .flags = ready ? 0 : KUI_DISABLED);
            kui_button(ui, "New contact", KUI_KEY("new"), .msg = MSG_NEW,
                       .variant = KUI_BUTTON_PRIMARY, .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'n'),
                       .tooltip = "Add a contact (Ctrl+N)", .flags = ready ? 0 : KUI_DISABLED);
        }
        kui_toolbar_line(ui);
        if (a->phase == PHASE_BROKEN)
            kui_infobar(ui, kui_key("broken"), KUI_C_DANGER, a->broken, 0);
        kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW,
                .pad = KUI_EDGES(12), .gap = 12) {
            if (a->phase == PHASE_LOADING) {
                kui_column(ui, KUI_KEY("loading"), .width = KUI_GROW, .height = KUI_GROW,
                           .align_x = KUI_CENTER, .align_y = KUI_CENTER, .gap = 10) {
                    kui_spinner(ui, KUI_KEY("spinner"), .name = "Reading your contacts");
                    kui_text(ui, "Reading your contacts", KUI_KEY("words"),
                             .color = KUI_TOKEN(KUI_C_TEXT_2));
                }
            } else if (ready && a->list.count == 0) {
                kui_empty(ui, "No contacts yet", "Press New contact to add the first one.",
                          KUI_KEY("empty"), .mark = KUI_MARK_SEARCH);
            } else if (ready) {
                view_list(ui, a);
                view_details(ui, a);
            }
        }
        kui_statusbar(ui, KUI_KEY("status")) {
            if (a->status[0])
                kui_text(ui, a->status, KUI_KEY("words"), .width = KUI_GROW,
                         .color = KUI_TOKEN(a->status_bad ? KUI_C_DANGER : KUI_C_TEXT_2));
            else if (ready)
                kui_textf(ui, KUI_P(KUI_KEY("words"), .width = KUI_GROW,
                                    .color = KUI_TOKEN(KUI_C_TEXT_2)),
                          a->list.count == 1 ? "%u contact" : "%u contacts", a->list.count);
        }
    }
    view_dialog(ui, a);
}

struct kui_app_def contacts_def(struct contacts_app *a)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "Contacts", .width = 720, .height = 480,
        .resizable = true, .state = a, .view = contacts_view, .update = contacts_update,
        .user = a, .close_msg = MSG_CLOSE, .setup = contacts_setup,
    };
}
