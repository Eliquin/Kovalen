/*
 * editor.c - the event editor, a dialog over the Calendar's window, and
 * its "Delete this event?" question.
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
 * in red instead of saving; nothing is written until it is right. A
 * repeating event is edited as a whole series (its date is the first
 * day). Keys: Tab / Shift+Tab move between the text fields, Enter saves,
 * Esc cancels - in the question, Enter deletes and Esc keeps it.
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
    field_set(&ed->fields[ED_TITLE], e->title, CAL_TITLE_MAX);
    field_set(&ed->fields[ED_DATE], date, 11);
    field_set(&ed->fields[ED_START], a, 6);
    field_set(&ed->fields[ED_END], b, 6);
    field_set(&ed->fields[ED_PLACE], e->place, CAL_PLACE_MAX);
    /* Notes are one line here: line breaks show as spaces until saved. */
    field_set(&ed->fields[ED_NOTES], e->notes, CAL_NOTES_MAX);
    for (size_t i = 0; i < ed->fields[ED_NOTES].length; i++)
        if (ed->fields[ED_NOTES].text[i] == '\n')
            ed->fields[ED_NOTES].text[i] = ' ';
    ed->all_day = all_day;
    ed->focus = ED_TITLE;
    ed->problem = NULL;
    ed->confirm = false;
    ed->open = true;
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
    if (!cal_parse_date(ed->fields[ED_DATE].text, &e->date)) {
        set_problem("Type the date as year-month-day, e.g. 2026-12-04.");
        ed->focus = ED_DATE;
        return false;
    }
    if (ed->all_day) {
        e->start = e->end = CAL_ALL_DAY;
    } else {
        int a, b;
        if (!cal_parse_time(ed->fields[ED_START].text, &a, false)) {
            set_problem("Type the start as hours:minutes, e.g. 14:00.");
            ed->focus = ED_START;
            return false;
        }
        if (!cal_parse_time(ed->fields[ED_END].text, &b, true)) {
            set_problem("Type the end as hours:minutes, e.g. 15:30.");
            ed->focus = ED_END;
            return false;
        }
        e->start = (int16_t)a;
        e->end = (int16_t)b;
    }
    strlcpy(e->title, ed->fields[ED_TITLE].text, sizeof e->title);
    strlcpy(e->place, ed->fields[ED_PLACE].text, sizeof e->place);
    strlcpy(e->notes, ed->fields[ED_NOTES].text, sizeof e->notes);
    const char *problem = cal_event_problem(e);
    if (problem != NULL) {
        set_problem(problem);
        ed->focus = e->title[0] == '\0' ? ED_TITLE : e->end <= e->start ? ED_END : ed->focus;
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

/* ------------------------------------------------------------ drawing -- */

static struct gfx_rect box_rect(struct gfx_surface *s, int32_t h)
{
    int32_t w = BOX_W < s->width - 16 ? BOX_W : s->width - 16;
    int32_t x = (s->width - w) / 2, y = (s->height - h) / 2;
    return gfx_rect_make(x, y < 8 ? 8 : y, w, h);
}

static unsigned hot(enum target_kind kind, int index)
{
    return app.hover.kind == kind && app.hover.index == index ? LOOK_HOT : 0;
}

/* "< label >": two arrow buttons around a value. */
static void draw_spinner(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, const char *text,
                         enum target_kind kind)
{
    struct gfx_rect left = gfx_rect_make(x, y, 30, LOOK_BUTTON_H);
    struct gfx_rect right = gfx_rect_make(x + w - 30, y, 30, LOOK_BUTTON_H);
    gfx_fill_round_rect(s, gfx_rect_make(x, y, w, LOOK_BUTTON_H), LOOK_RADIUS, LOOK_FIELD);
    uint32_t ink = look_button(s, left, NULL, LOOK_BUTTON_FLAT, hot(kind, -1));
    look_chevron(s, (float)left.x + 15.0f, (float)left.y + 15.0f, 2, ink);
    ink = look_button(s, right, NULL, LOOK_BUTTON_FLAT, hot(kind, 1));
    look_chevron(s, (float)right.x + 15.0f, (float)right.y + 15.0f, 3, ink);
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), gfx_rect_make(x + 30, y, w - 60, LOOK_BUTTON_H),
                     text, GFX_ALIGN_CENTER, LOOK_TEXT);
    target_add(kind, -1, 0, 0, left);
    target_add(kind, 1, 0, 0, right);
}

static void draw_field(struct gfx_surface *s, int index, struct gfx_rect r, const char *placeholder,
                       bool disabled)
{
    unsigned flags = disabled ? LOOK_OFF : (ed->focus == index && !ed->confirm ? LOOK_FOCUS : 0) |
                                               hot(T_ED_FIELD, index);
    field_draw(s, r, &ed->fields[index], placeholder, flags);
    if (!disabled)
        target_add(T_ED_FIELD, index, 0, 0, r);
}

static void draw_label(struct gfx_surface *s, int32_t x, int32_t y, const char *text)
{
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), gfx_rect_make(x, y, LABEL_W, LOOK_FIELD_H),
                     text, GFX_ALIGN_LEFT, LOOK_TEXT_2);
}

static void draw_confirm(struct gfx_surface *s)
{
    look_dim(s, gfx_surface_rect(s));
    int32_t w = 400 < s->width - 16 ? 400 : s->width - 16;
    struct gfx_rect box = gfx_rect_make((s->width - w) / 2, (s->height - 180) / 2, w, 180);
    int32_t y = look_dialog(s, box, "Delete event?");
    char text[CAL_TITLE_MAX + 96];
    snprintf(text, sizeof text, "\xE2\x80\x9C%s\xE2\x80\x9D will be removed from your calendar.%s",
             ed->event.title,
             ed->event.repeat != CAL_REPEAT_NONE ? " All its repeats go with it." : "");
    gfx_draw_text_wrapped(s, look_font(LOOK_FONT_NORMAL),
                          gfx_rect_make(box.x + PAD, y + 4, box.w - 2 * PAD, 44), text,
                          GFX_ALIGN_LEFT, LOOK_TEXT_2);
    int32_t by = box.y + box.h - PAD - LOOK_BUTTON_H;
    int32_t dw = look_button_width("Delete"), cw = look_button_width("Cancel");
    struct gfx_rect del = gfx_rect_make(box.x + box.w - PAD - dw, by, dw, LOOK_BUTTON_H);
    struct gfx_rect cancel = gfx_rect_make(del.x - 10 - cw, by, cw, LOOK_BUTTON_H);
    look_button(s, cancel, "Cancel", LOOK_BUTTON_NORMAL, hot(T_CF_CANCEL, 0));
    look_button(s, del, "Delete", LOOK_BUTTON_DANGER, hot(T_CF_DELETE, 0));
    target_add(T_CF_CANCEL, 0, 0, 0, cancel);
    target_add(T_CF_DELETE, 0, 0, 0, del);
}

void editor_paint(struct gfx_surface *s)
{
    look_dim(s, gfx_surface_rect(s));
    int32_t h = 64 + 8 * ROW_H + 30 + LOOK_BUTTON_H + PAD;
    struct gfx_rect box = box_rect(s, h);
    int32_t y = look_dialog(s, box, ed->existing ? "Edit event" : "New event") + 4;
    int32_t lx = box.x + PAD, fx = lx + LABEL_W, fw = box.x + box.w - PAD - fx;

    draw_label(s, lx, y, "Title");
    draw_field(s, ED_TITLE, gfx_rect_make(fx, y, fw, LOOK_FIELD_H), "What is it?", false);
    y += ROW_H;

    draw_label(s, lx, y, "Date");
    draw_field(s, ED_DATE, gfx_rect_make(fx, y, 124, LOOK_FIELD_H), "YYYY-MM-DD", false);
    int32_t right = box.x + box.w - PAD;
    struct gfx_rect sw = look_switch(s, right, y + LOOK_FIELD_H / 2, ed->all_day,
                                     hot(T_ED_ALLDAY, 0));
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), gfx_rect_make(sw.x - 70, y, 62, LOOK_FIELD_H),
                     "All day", GFX_ALIGN_RIGHT, LOOK_TEXT_2);
    target_add(T_ED_ALLDAY, 0, 0, 0, gfx_rect_make(sw.x - 70, y, sw.w + 70, LOOK_FIELD_H));
    y += ROW_H;

    draw_label(s, lx, y, "Time");
    draw_field(s, ED_START, gfx_rect_make(fx, y, 76, LOOK_FIELD_H), "HH:MM", ed->all_day);
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), gfx_rect_make(fx + 76, y, 24, LOOK_FIELD_H),
                     "\xE2\x80\x93", GFX_ALIGN_CENTER, ed->all_day ? LOOK_DISABLED : LOOK_TEXT_2);
    draw_field(s, ED_END, gfx_rect_make(fx + 100, y, 76, LOOK_FIELD_H), "HH:MM", ed->all_day);
    y += ROW_H;

    draw_label(s, lx, y, "Repeat");
    draw_spinner(s, fx, y, 220, cal_repeat_label(ed->event.repeat), T_ED_REPEAT);
    y += ROW_H;

    char remind[40];
    cal_reminder_label(ed->event.remind, remind, sizeof remind);
    draw_label(s, lx, y, "Reminder");
    draw_spinner(s, fx, y, 220, remind, T_ED_REMIND);
    y += ROW_H;

    draw_label(s, lx, y, "Colour");
    for (int c = 0; c < CAL_COLOR_COUNT; c++) {
        struct gfx_rect r = gfx_rect_make(fx + c * 34, y + 2, 26, 26);
        float cx = (float)r.x + 13.0f, cy = (float)r.y + 13.0f;
        if (ed->event.color == c)
            gfx_draw_circle(s, cx, cy, 12.5f, 2.0f, LOOK_TEXT);
        else if (hot(T_ED_COLOR, c))
            gfx_draw_circle(s, cx, cy, 12.5f, 1.5f, LOOK_TEXT_3);
        gfx_fill_circle(s, cx, cy, 9.0f, event_color(c));
        target_add(T_ED_COLOR, c, 0, 0, r);
    }
    y += ROW_H;

    draw_label(s, lx, y, "Place");
    draw_field(s, ED_PLACE, gfx_rect_make(fx, y, fw, LOOK_FIELD_H), "Where? (optional)", false);
    y += ROW_H;
    draw_label(s, lx, y, "Notes");
    draw_field(s, ED_NOTES, gfx_rect_make(fx, y, fw, LOOK_FIELD_H), "Anything else (optional)",
               false);
    y += ROW_H;

    if (ed->problem != NULL)
        gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), gfx_rect_make(fx, y, fw, 22), ed->problem,
                         GFX_ALIGN_LEFT, LOOK_DANGER);

    int32_t by = box.y + box.h - PAD - LOOK_BUTTON_H;
    int32_t sw_w = look_button_width("Save"), cw = look_button_width("Cancel");
    struct gfx_rect save_r = gfx_rect_make(right - sw_w, by, sw_w, LOOK_BUTTON_H);
    struct gfx_rect cancel = gfx_rect_make(save_r.x - 10 - cw, by, cw, LOOK_BUTTON_H);
    look_button(s, save_r, "Save", LOOK_BUTTON_PRIMARY, hot(T_ED_SAVE, 0));
    look_button(s, cancel, "Cancel", LOOK_BUTTON_NORMAL, hot(T_ED_CANCEL, 0));
    target_add(T_ED_SAVE, 0, 0, 0, save_r);
    target_add(T_ED_CANCEL, 0, 0, 0, cancel);
    if (ed->existing) {
        struct gfx_rect del = gfx_rect_make(lx, by, look_button_width("Delete"), LOOK_BUTTON_H);
        look_button(s, del, "Delete", LOOK_BUTTON_DANGER, hot(T_ED_DELETE, 0));
        target_add(T_ED_DELETE, 0, 0, 0, del);
    }
    if (ed->confirm)
        draw_confirm(s);
}

/* -------------------------------------------------------------- input -- */

static bool field_usable(int index)
{
    return !(ed->all_day && (index == ED_START || index == ED_END));
}

static void cycle_focus(int step)
{
    int f = ed->focus;
    for (int i = 0; i < ED_FIELDS; i++) {
        f = (f + step + ED_FIELDS) % ED_FIELDS;
        if (field_usable(f))
            break;
    }
    ed->focus = f;
}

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

void editor_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (ed->confirm) {
        if (e->key == KEY_ESCAPE)
            ed->confirm = false;
        else if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER)
            delete_event();
        return;
    }
    bool shift = (e->modifiers & (MOD_LEFT_SHIFT | MOD_RIGHT_SHIFT)) != 0;
    switch (e->key) {
    case KEY_ESCAPE:
        close_editor();
        return;
    case KEY_ENTER: case KEY_KP_ENTER:
        save();
        return;
    case KEY_TAB:
        cycle_focus(shift ? -1 : 1);
        return;
    default:
        break;
    }
    if (!field_usable(ed->focus))
        ed->focus = ED_TITLE;
    if (field_key(&ed->fields[ed->focus], e))
        ed->problem = NULL;
}

void editor_click(const struct target *t, int32_t x)
{
    switch (t->kind) {
    case T_ED_FIELD:
        if (t->index >= 0 && t->index < ED_FIELDS && field_usable(t->index)) {
            ed->focus = t->index;
            field_click(&ed->fields[t->index], t->rect, x);
        }
        break;
    case T_ED_ALLDAY:
        ed->all_day = !ed->all_day;
        if (!field_usable(ed->focus))
            ed->focus = ED_TITLE;
        ed->problem = NULL;
        break;
    case T_ED_REPEAT:
        ed->event.repeat = (uint8_t)((ed->event.repeat + t->index + CAL_REPEAT_COUNT) %
                                     CAL_REPEAT_COUNT);
        break;
    case T_ED_REMIND:
        step_reminder(t->index);
        break;
    case T_ED_COLOR:
        if (t->index >= 0 && t->index < CAL_COLOR_COUNT)
            ed->event.color = (uint8_t)t->index;
        break;
    case T_ED_DELETE:
        ed->confirm = true;
        break;
    case T_ED_CANCEL:
        close_editor();
        break;
    case T_ED_SAVE:
        save();
        break;
    case T_CF_CANCEL:
        ed->confirm = false;
        break;
    case T_CF_DELETE:
        delete_event();
        break;
    default:
        break;
    }
}
