/*
 * editor.c - the event editor, a dialog over the Calendar's window, and
 * its "Delete this event?" question - both toolkit dialogs (kui).
 *
 *   +-- New event ------------------------------------------+
 *   | Title     [Meeting with Ana                      ]    |
 *   | Date      [2026-12-04]          All day  (o  )       |
 *   | Time      [14:00] - [15:00]                           |
 *   | Repeat    <  Every week  >                            |
 *   | Reminder  <  15 minutes before  >                     |
 *   | Colour    (o) (o) (o) (o) (o) (o) (o)                 |
 *   | Place     [Room 2                                ]    |
 *   | Notes     [                                      ]    |
 *   |   The end must be after the start.                    |
 *   | [Delete]                          [Cancel]  [Save]    |
 *   +-------------------------------------------------------+
 *
 * Dates and times are typed (2026-12-04, 14:00), the rest is clicked.
 * Save checks everything with cal_event_problem() and says what is wrong
 * in red instead of saving - and gives that field the keys; nothing is
 * written until it is right. A repeating event is edited as a whole
 * series (its date is the first day). Keys are the toolkit's: Tab and
 * Shift+Tab move through the dialog, Enter in a text box saves, Esc
 * cancels; in the question, Esc keeps the event.
 *
 * The text boxes' text is the editor's (ed->fields); each edit comes as a
 * message. Each opening is a new dialog (its generation in the key), so
 * the title takes the keys again, as a new pop-up's first box does.
 */
#include "calapp.h"

#define BOX_W       500
#define ROW_H       40
#define LABEL_W     96
#define PAD         22

static struct editor *ed = &app.editor;

static void fill_fields(void)
{
    const struct cal_event *e = &ed->event;
    char date[11], a[6], b[6];
    cal_format_iso(e->date, date);
    bool all_day = e->start == CAL_ALL_DAY;
    cal_format_time(all_day ? 9 * 60 : e->start, a);
    cal_format_time(all_day ? 10 * 60 : e->end, b);
    strlcpy(ed->fields[ED_TITLE], e->title, CAL_TITLE_MAX);
    strlcpy(ed->fields[ED_DATE], date, 11);
    strlcpy(ed->fields[ED_START], a, 6);
    strlcpy(ed->fields[ED_END], b, 6);
    strlcpy(ed->fields[ED_PLACE], e->place, CAL_PLACE_MAX);
    /* Notes are one line here: line breaks show as spaces until saved. */
    strlcpy(ed->fields[ED_NOTES], e->notes, CAL_NOTES_MAX);
    for (size_t i = 0; ed->fields[ED_NOTES][i] != '\0'; i++)
        if (ed->fields[ED_NOTES][i] == '\n')
            ed->fields[ED_NOTES][i] = ' ';
    ed->all_day = all_day;
    ed->problem = NULL;
    ed->confirm = false;
    ed->focus_to = -1;
    ed->open = true;
    ed->generation++;
}

void editor_open_new(struct cal_date date, int start)
{
    cal_event_init(&ed->event, date);
    if (start >= 0) {
        if (start > 23 * 60)
            start = 23 * 60;
        ed->event.start = (int16_t)start;
        ed->event.end = (int16_t)(start + 60);
        ed->event.remind = CAL_QUICK_REMINDER;
    }
    ed->existing = false;
    fill_fields();
}

void editor_open_event(const struct cal_event *e)
{
    ed->event = *e;
    ed->existing = true;
    fill_fields();
}

static void close_editor(void)
{
    ed->open = false;
    ed->confirm = false;
}

/* ------------------------------------------------------------- saving -- */

static void set_problem(const char *text)
{
    strlcpy(ed->problem_text, text, sizeof ed->problem_text);
    ed->problem = ed->problem_text;
}

/* The fields -> ed->event; false (with the problem set) if one is wrong. */
static bool read_fields(void)
{
    struct cal_event *e = &ed->event;
    if (!cal_parse_date(ed->fields[ED_DATE], &e->date)) {
        set_problem("Type the date as year-month-day, e.g. 2026-12-04.");
        ed->focus_to = ED_DATE;
        return false;
    }
    if (ed->all_day) {
        e->start = e->end = CAL_ALL_DAY;
    } else {
        int a, b;
        if (!cal_parse_time(ed->fields[ED_START], &a, false)) {
            set_problem("Type the start as hours:minutes, e.g. 14:00.");
            ed->focus_to = ED_START;
            return false;
        }
        if (!cal_parse_time(ed->fields[ED_END], &b, true)) {
            set_problem("Type the end as hours:minutes, e.g. 15:30.");
            ed->focus_to = ED_END;
            return false;
        }
        e->start = (int16_t)a;
        e->end = (int16_t)b;
    }
    strlcpy(e->title, ed->fields[ED_TITLE], sizeof e->title);
    strlcpy(e->place, ed->fields[ED_PLACE], sizeof e->place);
    strlcpy(e->notes, ed->fields[ED_NOTES], sizeof e->notes);
    const char *problem = cal_event_problem(e);
    if (problem != NULL) {
        set_problem(problem);
        ed->focus_to = e->title[0] == '\0' ? ED_TITLE : e->end <= e->start ? ED_END : -1;
        return false;
    }
    return true;
}

static void save(void)
{
    if (!read_fields())
        return;
    int err = ed->existing ? cal_store_update(&app.store, &ed->event)
                           : cal_store_add(&app.store, &ed->event);
    if (err < 0) {
        char text[96];
        if (err == -ENOENT)
            snprintf(text, sizeof text, "This event was deleted meanwhile (by another program).");
        else
            snprintf(text, sizeof text, "Couldn't save: %s.", error_name(-err));
        set_problem(text);
        return;
    }
    app.selected = ed->event.date;
    close_editor();
}

static void delete_event(void)
{
    int err = cal_store_remove(&app.store, ed->event.id);
    if (err < 0 && err != -ENOENT) {
        char text[96];
        snprintf(text, sizeof text, "Couldn't delete: %s.", error_name(-err));
        ed->confirm = false;
        set_problem(text);
        return;
    }
    close_editor();
}

/* ----------------------------------------------------------- the view -- */

static const struct {
    const char *key, *label, *placeholder;
    size_t max;                         /* bytes with the NUL */
} fields[ED_FIELDS] = {
    [ED_TITLE] = { "title", "Title", "What is it?", CAL_TITLE_MAX },
    [ED_DATE]  = { "date", "Date", "YYYY-MM-DD", 11 },
    [ED_START] = { "start", "Time", "HH:MM", 6 },
    [ED_END]   = { "end", "Time", "HH:MM", 6 },
    [ED_PLACE] = { "place", "Place", "Where? (optional)", CAL_PLACE_MAX },
    [ED_NOTES] = { "notes", "Notes", "Anything else (optional)", CAL_NOTES_MAX },
};

static kui_id dialog_id(void)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")),
                        kui_key_n("editor", ed->generation));
}

kui_id editor_field_id(int field)
{
    if (field < 0 || field >= ED_FIELDS)
        return 0;
    /* dialog / rows / the row / box; the end time's column is in the
     * start time's row */
    kui_id row = kui_child_id(dialog_id(), kui_key("rows"));
    if (field == ED_END)
        row = kui_child_id(row, kui_key(fields[ED_START].key));
    return kui_child_id(kui_child_id(row, kui_key(fields[field].key)), kui_key("box"));
}

static void label(kui_ui *ui, const char *text)
{
    kui_text(ui, text, .width = KUI_FIXED(LABEL_W), .height = KUI_FIXED(LOOK_FIELD_H),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
}

static void field(kui_ui *ui, int index, int32_t width)
{
    bool off = ed->all_day && (index == ED_START || index == ED_END);
    kui_field(ui, ed->fields[index], KUI_KEY("box"), .msg = MSG_ED_FIELD + index,
              .placeholder = fields[index].placeholder,
              .max_length = (uint32_t)fields[index].max - 1, .width = KUI_FIXED(width),
              .height = KUI_FIXED(LOOK_FIELD_H), .flags = off ? KUI_DISABLED : 0,
              .name = index == ED_START ? "Start" : index == ED_END ? "End"
                                                                    : fields[index].label);
}

/* "< label >": two arrow buttons around a value, on a field's face. */
static void chooser(kui_ui *ui, const char *key, const char *text, uint32_t msg,
                    const char *what)
{
    kui_row(ui, KUI_KEY(key), .width = KUI_FIXED(220), .height = KUI_FIXED(LOOK_BUTTON_H),
            .background = KUI_TOKEN(KUI_C_FIELD), .radius = LOOK_RADIUS,
            .align_y = KUI_CENTER) {
        char name[48];
        snprintf(name, sizeof name, "Previous %s", what);
        kui_button(ui, "", KUI_KEY("less"), .variant = KUI_BUTTON_ICON,
                   .mark = KUI_MARK_CHEVRON_LEFT, .msg = msg, .value = -1, .name = name,
                   .width = KUI_FIXED(30), .height = KUI_FIXED(LOOK_BUTTON_H));
        kui_text(ui, text, KUI_KEY("value"), .width = KUI_GROW, .text_align = KUI_CENTER);
        snprintf(name, sizeof name, "Next %s", what);
        kui_button(ui, "", KUI_KEY("more"), .variant = KUI_BUTTON_ICON,
                   .mark = KUI_MARK_CHEVRON_RIGHT, .msg = msg, .value = 1, .name = name,
                   .width = KUI_FIXED(30), .height = KUI_FIXED(LOOK_BUTTON_H));
    }
}

static void confirm_view(kui_ui *ui)
{
    int32_t w = 400 < app.width - 16 ? 400 : app.width - 16;
    kui_dialog_open(ui, KUI_P(KUI_KEY_N("confirm", ed->generation), .msg = MSG_CF_CLOSE,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(180),
                              .pad = { .left = PAD, .top = 18, .right = PAD, .bottom = PAD },
                              .gap = 4),
                    "Delete event?");
    char text[CAL_TITLE_MAX + 96];
    snprintf(text, sizeof text, "\xE2\x80\x9C%s\xE2\x80\x9D will be removed from your calendar.%s",
             ed->event.title,
             ed->event.repeat != CAL_REPEAT_NONE ? " All its repeats go with it." : "");
    kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_FIXED(44),
             .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .gap = 10, .align_x = KUI_END) {
        kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_CF_CANCEL,
                   .width = KUI_FIXED(look_button_width("Cancel")),
                   .height = KUI_FIXED(LOOK_BUTTON_H));
        kui_button(ui, "Delete", KUI_KEY("delete"), .msg = MSG_CF_DELETE,
                   .variant = KUI_BUTTON_DANGER, .width = KUI_FIXED(look_button_width("Delete")),
                   .height = KUI_FIXED(LOOK_BUTTON_H));
    }
    kui_close(ui);
}

void editor_view(kui_ui *ui)
{
    if (!ed->open)
        return;
    int32_t w = BOX_W < app.width - 16 ? BOX_W : app.width - 16;
    int32_t h = 64 + 8 * ROW_H + 30 + LOOK_BUTTON_H + PAD;
    int32_t fw = w - 2 * PAD - LABEL_W;
    kui_dialog_open(ui, KUI_P(KUI_KEY_N("editor", ed->generation), .msg = MSG_ED_CLOSE,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(h),
                              .pad = { .left = PAD, .top = 18, .right = PAD, .bottom = PAD },
                              .gap = 4),
                    ed->existing ? "Edit event" : "New event");
    /* the rows touch, 40 points apart, as they always have; the dialog's
     * gap is only the 4 points under its title */
    kui_column(ui, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_row(ui, KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H)) {
            label(ui, "Title");
            field(ui, ED_TITLE, fw);
        }
        kui_row(ui, KUI_KEY("date"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H)) {
            label(ui, "Date");
            field(ui, ED_DATE, 124);
            kui_box(ui, .width = KUI_GROW);
            kui_text(ui, "All day", .width = KUI_FIXED(62), .height = KUI_FIXED(LOOK_FIELD_H),
                     .text_align = KUI_END, .color = KUI_TOKEN(KUI_C_TEXT_2));
            /* the switch keeps 8 points before its pill (its empty label) */
            kui_row(ui, .height = KUI_FIXED(LOOK_FIELD_H), .align_y = KUI_CENTER)
                kui_switch(ui, "", KUI_KEY("allday"), .checked = ed->all_day, .msg = MSG_ED_ALLDAY,
                           .name = "All day");
        }
        kui_row(ui, KUI_KEY("start"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H)) {
            label(ui, "Time");
            field(ui, ED_START, 76);
            kui_text(ui, "\xE2\x80\x93", .width = KUI_FIXED(24), .height = KUI_FIXED(LOOK_FIELD_H),
                     .text_align = KUI_CENTER,
                     .color = KUI_TOKEN(ed->all_day ? KUI_C_DISABLED : KUI_C_TEXT_2));
            kui_column(ui, KUI_KEY("end"))
                field(ui, ED_END, 76);
        }
        kui_row(ui, KUI_KEY("repeat"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H)) {
            label(ui, "Repeat");
            chooser(ui, "choose", cal_repeat_label(ed->event.repeat), MSG_ED_REPEAT, "repeat");
        }
        char remind[40];
        cal_reminder_label(ed->event.remind, remind, sizeof remind);
        kui_row(ui, KUI_KEY("remind"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H)) {
            label(ui, "Reminder");
            chooser(ui, "choose", remind, MSG_ED_REMIND, "reminder");
        }
        kui_row(ui, KUI_KEY("colour"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H)) {
            label(ui, "Colour");
            uint32_t colours[CAL_COLOR_COUNT];
            for (int c = 0; c < CAL_COLOR_COUNT; c++)
                colours[c] = event_color(c);
            kui_colours(ui, kui_key("swatches"), colours, CAL_COLOR_COUNT, ed->event.color,
                        MSG_ED_COLOR, 0);
        }
        kui_row(ui, KUI_KEY("place"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H)) {
            label(ui, "Place");
            field(ui, ED_PLACE, fw);
        }
        kui_row(ui, KUI_KEY("notes"), .width = KUI_GROW, .height = KUI_FIXED(ROW_H)) {
            label(ui, "Notes");
            field(ui, ED_NOTES, fw);
        }
        kui_row(ui, KUI_KEY("problem"), .width = KUI_GROW, .height = KUI_FIXED(22),
                .pad = { .left = LABEL_W }) {
            if (ed->problem != NULL)
                kui_text(ui, ed->problem, KUI_KEY("text"), .width = KUI_GROW,
                         .color = KUI_TOKEN(KUI_C_DANGER));
        }
        kui_box(ui, .height = KUI_GROW);
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(LOOK_BUTTON_H),
                .gap = 10) {
            if (ed->existing)
                kui_button(ui, "Delete", KUI_KEY("delete"), .msg = MSG_ED_DELETE,
                           .variant = KUI_BUTTON_DANGER,
                           .width = KUI_FIXED(look_button_width("Delete")),
                           .height = KUI_FIXED(LOOK_BUTTON_H));
            kui_box(ui, .width = KUI_GROW);
            kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = MSG_ED_CANCEL,
                       .width = KUI_FIXED(look_button_width("Cancel")),
                       .height = KUI_FIXED(LOOK_BUTTON_H));
            kui_button(ui, "Save", KUI_KEY("save"), .msg = MSG_ED_SAVE, .variant = KUI_BUTTON_PRIMARY,
                       .width = KUI_FIXED(look_button_width("Save")),
                       .height = KUI_FIXED(LOOK_BUTTON_H));
        }
    }
    kui_close(ui);
    if (ed->confirm)
        confirm_view(ui);
}

/* ------------------------------------------------------------- input -- */

/* The next reminder choice up or down from the current value. */
static void step_reminder(int step)
{
    int n = cal_reminder_choice_count, at = -1;
    for (int i = 0; i < n; i++)
        if (cal_reminder_choices[i] == ed->event.remind)
            at = i;
    if (at < 0) {
        /* A value typed into the file by hand: the nearest choice below. */
        at = 0;
        for (int i = 0; i < n; i++)
            if (cal_reminder_choices[i] <= ed->event.remind)
                at = i;
    }
    at = (at + step + n) % n;
    ed->event.remind = cal_reminder_choices[at];
}

bool editor_message(const struct kui_msg *m)
{
    if (m->msg >= MSG_ED_FIELD && m->msg < MSG_ED_FIELD + ED_FIELDS) {
        int index = (int)(m->msg - MSG_ED_FIELD);
        size_t max = fields[index].max - 1;
        size_t n = m->text_len < max ? m->text_len : max;
        if (m->text != NULL)
            memcpy(ed->fields[index], m->text, n);
        ed->fields[index][n] = '\0';
        ed->problem = NULL;
        if (m->value == KUI_EDIT_SUBMIT && ed->open && !ed->confirm)
            save();                     /* Enter in a box saves */
        return true;
    }
    switch (m->msg) {
    case MSG_ED_ALLDAY:
        ed->all_day = m->value != 0;
        ed->problem = NULL;
        return true;
    case MSG_ED_REPEAT:
        ed->event.repeat = (uint8_t)((ed->event.repeat + (int)m->value + CAL_REPEAT_COUNT) %
                                     CAL_REPEAT_COUNT);
        return true;
    case MSG_ED_REMIND:
        step_reminder((int)m->value);
        return true;
    case MSG_ED_COLOR:
        if (m->value >= 0 && m->value < CAL_COLOR_COUNT)
            ed->event.color = (uint8_t)m->value;
        return true;
    case MSG_ED_DELETE:
        ed->confirm = true;
        return true;
    case MSG_ED_CANCEL:
    case MSG_ED_CLOSE:
        close_editor();
        return true;
    case MSG_ED_SAVE:
        save();
        return true;
    case MSG_CF_CANCEL:
    case MSG_CF_CLOSE:
        ed->confirm = false;
        return true;
    case MSG_CF_DELETE:
        delete_event();
        return true;
    default:
        return false;
    }
}
