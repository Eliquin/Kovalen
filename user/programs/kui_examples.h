/*
 * kui_examples.h - the toolkit's two first apps (TOOLKIT.md section 11,
 * TK3: "the counter example and a to-do list app run"): a counter and a
 * to-do list, each a state, a view and an update and nothing else.
 *
 * The programs kuicounter and kuitodo run them in a window (kui_run);
 * their --selftest and the host tests (tests/host/kui_core_test.c) run the
 * very same code without a screen, through kui_app_*. A reader learning
 * the toolkit starts here.
 */
#ifndef KUI_EXAMPLES_H
#define KUI_EXAMPLES_H

/* The includer brings the C library (kovalen.h on Kovalen; the host's
 * <string.h> in tests), as kuitest_sample.h does. */
#include "kui/kui.h"

/* ------------------------------------------------------------ counter -- */

enum { COUNTER_ADD = 1, COUNTER_RESET, COUNTER_UNDO, COUNTER_REDO, COUNTER_AUTO,
       COUNTER_TICK };

struct counter {
    int32_t count;
    int32_t timer;                      /* counting by itself: the timer's id */
};

static inline void counter_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct counter *s = state;
    kui_column(ui, KUI_KEY("counter"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(24), .gap = 16, .align_x = KUI_CENTER, .align_y = KUI_CENTER) {
        kui_textf(ui, KUI_P(KUI_KEY("count"), .font = KUI_FONT(KUI_F_DISPLAY)), "%d",
                  (int)s->count);
        kui_row(ui, KUI_KEY("buttons"), .gap = 8) {
            kui_button(ui, "Add one", KUI_KEY("add"), .variant = KUI_BUTTON_PRIMARY,
                       .msg = COUNTER_ADD);
            kui_button(ui, "Reset", KUI_KEY("reset"), .msg = COUNTER_RESET,
                       .flags = s->count == 0 ? KUI_DISABLED : 0);
        }
        kui_row(ui, KUI_KEY("history"), .gap = 8) {
            kui_button(ui, "Undo", KUI_KEY("undo"), .variant = KUI_BUTTON_FLAT,
                       .msg = COUNTER_UNDO);
            kui_button(ui, "Redo", KUI_KEY("redo"), .variant = KUI_BUTTON_FLAT,
                       .msg = COUNTER_REDO);
        }
        kui_switch(ui, "Count by itself", KUI_KEY("auto"), .checked = s->timer != 0,
                   .msg = COUNTER_AUTO);
    }
}

static inline void counter_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct counter *s = state;
    switch (m->msg) {
    case COUNTER_ADD:
        s->count++;
        kui_undoable(app);
        break;
    case COUNTER_RESET:
        s->count = 0;
        kui_undoable(app);
        break;
    case COUNTER_UNDO:
        kui_undo(app);
        break;
    case COUNTER_REDO:
        kui_redo(app);
        break;
    case COUNTER_AUTO:
        if (s->timer != 0) {
            kui_timer_stop(app, s->timer);
            s->timer = 0;
        } else {
            int id = kui_timer_start(app, COUNTER_TICK, 1000, true);
            s->timer = id > 0 ? id : 0;
        }
        break;
    case COUNTER_TICK:
        if (m->value == s->timer)
            s->count++;
        break;
    default:
        break;
    }
}

/* The same window written as a layout file (TK3b; kui.h "layout files"):
 * what a designer would save. The program binds the file's names to its
 * state - {count}, {nothing}, {counting} and the messages - and the
 * window it draws is the very one counter_view describes, pixel for pixel
 * (the host tests check it). */
static const char counter_layout_xml[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<kui-layout version=\"1\">\n"
    "  <column key=\"counter\" width=\"*\" height=\"*\" pad=\"24\" gap=\"16\" align-x=\"center\" "
    "align-y=\"center\">\n"
    "    <text key=\"count\" font=\"display\">{count}</text>\n"
    "    <row key=\"buttons\" gap=\"8\">\n"
    "      <button key=\"add\" variant=\"primary\" msg=\"add\">Add one</button>\n"
    "      <button key=\"reset\" disabled=\"{nothing}\" msg=\"reset\">Reset</button>\n"
    "    </row>\n"
    "    <row key=\"history\" gap=\"8\">\n"
    "      <button key=\"undo\" variant=\"flat\" msg=\"undo\">Undo</button>\n"
    "      <button key=\"redo\" variant=\"flat\" msg=\"redo\">Redo</button>\n"
    "    </row>\n"
    "    <switch key=\"auto\" checked=\"{counting}\" msg=\"auto\">Count by itself</switch>\n"
    "  </column>\n"
    "</kui-layout>\n";

static const struct kui_layout_msg counter_msgs[] = {
    { "add", COUNTER_ADD }, { "reset", COUNTER_RESET }, { "undo", COUNTER_UNDO },
    { "redo", COUNTER_REDO }, { "auto", COUNTER_AUTO },
};

struct counter_values {
    const struct counter *s;
    char count[16];
};

static inline const char *counter_text(void *user, const char *name)
{
    struct counter_values *v = user;
    return strcmp(name, "count") == 0 ? v->count : NULL;
}

static inline bool counter_number(void *user, const char *name, int64_t *value)
{
    struct counter_values *v = user;
    if (strcmp(name, "nothing") == 0)
        *value = v->s->count == 0;
    else if (strcmp(name, "counting") == 0)
        *value = v->s->timer != 0;
    else
        return false;
    return true;
}

/* view, with `user` the loaded layout (kui_layout_load(counter_layout_xml)) */
static inline void counter_layout_view(kui_ui *ui, const void *state, void *user)
{
    struct counter_values v = { .s = state };
    snprintf(v.count, sizeof v.count, "%d", (int)v.s->count);
    struct kui_layout_binding b = {
        .size = sizeof b, .msgs = counter_msgs,
        .msg_count = sizeof counter_msgs / sizeof counter_msgs[0], .user = &v,
        .text = counter_text, .number = counter_number,
    };
    kui_layout_view(ui, (const kui_layout *)user, &b);
}

/* ------------------------------------------------------------- to-do -- */

#define TODO_ITEMS 64
#define TODO_TEXT  96

enum { TODO_DRAFT = 1, TODO_ADD, TODO_CHOOSE, TODO_CLEAR_DONE, TODO_CLOSE, TODO_DELETE_CHOSEN,
       TODO_TOGGLE = 1000, TODO_DELETE = 2000 };

struct todo {
    char    draft[TODO_TEXT];           /* the text box's text                */
    struct {
        char text[TODO_TEXT];
        bool done;
    } items[TODO_ITEMS];
    int32_t count;
    int32_t chosen;                     /* the list's chosen row, -1 none      */
    bool    full;                       /* the last Add found no room          */
};

static inline int32_t todo_left(const struct todo *s)
{
    int32_t left = 0;
    for (int32_t i = 0; i < s->count; i++)
        left += !s->items[i].done;
    return left;
}

static inline void todo_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct todo *s = state;
    kui_column(ui, KUI_KEY("todo"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(16), .gap = 12) {
        /* TK3c: Delete takes the chosen item away (the text box keeps its
         * own Delete while it has the keys) */
        kui_command(ui, KUI_KEY("delete-chosen"), .name = "Delete the chosen item",
                    .msg = TODO_DELETE_CHOSEN, .shortcut = KUI_SHORTCUT(0, KUI_KEY_DELETE),
                    .flags = s->chosen < 0 ? KUI_DISABLED : 0);
        kui_text(ui, "To do", KUI_KEY("title"), .font = KUI_FONT(KUI_F_TITLE));
        kui_row(ui, KUI_KEY("entry"), .width = KUI_GROW, .gap = 8) {
            kui_field(ui, s->draft, KUI_KEY("draft"), .width = KUI_GROW, .msg = TODO_DRAFT,
                      .placeholder = "Something to do", .max_length = TODO_TEXT - 1,
                      .name = "New item");
            kui_button(ui, "Add", KUI_KEY("add"), .variant = KUI_BUTTON_PRIMARY,
                       .msg = TODO_ADD,
                       .flags = s->draft[0] == '\0' || s->count == TODO_ITEMS ? KUI_DISABLED : 0);
        }
        if (s->full)
            kui_infobar(ui, kui_key("full"), KUI_C_WARNING,
                        "The list is full: delete an item to add another.", 0);
        if (s->count == 0) {
            kui_empty(ui, "Nothing to do", "Type something above and press Enter.",
                      KUI_KEY("empty"), .mark = KUI_MARK_CHECK);
        } else {
            struct kui_range in;
            kui_list(ui, in, KUI_KEY("items"), .count = (uint32_t)s->count, .value = s->chosen,
                     .msg = TODO_CHOOSE, .width = KUI_GROW, .height = KUI_GROW,
                     .item_height = 36, .name = "Items") {
                for (uint32_t k = 0; k < in.count; k++) {
                    uint32_t i = in.first + k;
                    kui_item(ui, KUI_KEY_N("item", i), .value = (int32_t)i,
                             .checked = (int32_t)i == s->chosen, .gap = 10,
                             .align_y = KUI_CENTER, .pad = { .left = 8, .right = 4 }) {
                        kui_checkbox(ui, "", KUI_KEY("done"), .checked = s->items[i].done,
                                     .msg = TODO_TOGGLE + i, .name = s->items[i].text);
                        kui_text(ui, s->items[i].text, KUI_KEY("text"), .width = KUI_GROW,
                                 .color = KUI_TOKEN(s->items[i].done ? KUI_C_TEXT_3 : KUI_C_TEXT));
                        kui_button(ui, "", KUI_KEY("delete"), .variant = KUI_BUTTON_ICON,
                                   .mark = KUI_MARK_CROSS, .name = "Delete",
                                   .msg = TODO_DELETE + i);
                    }
                }
            }
        }
        kui_row(ui, KUI_KEY("footer"), .width = KUI_GROW, .align_y = KUI_CENTER) {
            kui_textf(ui, KUI_P(KUI_KEY("left"), .width = KUI_GROW,
                                .color = KUI_TOKEN(KUI_C_TEXT_2)),
                      "%d left", (int)todo_left(s));
            kui_button(ui, "Clear done", KUI_KEY("clear"), .variant = KUI_BUTTON_FLAT,
                       .msg = TODO_CLEAR_DONE, .tooltip = "Take the ticked items away",
                       .flags = todo_left(s) == s->count ? KUI_DISABLED : 0);
        }
    }
}

static inline void todo_add(struct todo *s)
{
    if (s->draft[0] == '\0')
        return;
    if (s->count == TODO_ITEMS) {
        s->full = true;
        return;
    }
    memcpy(s->items[s->count].text, s->draft, TODO_TEXT);
    s->items[s->count].done = false;
    s->chosen = s->count;
    s->count++;
    s->draft[0] = '\0';
}

static inline void todo_delete(struct todo *s, int32_t i)
{
    memmove(&s->items[i], &s->items[i + 1], (size_t)(s->count - i - 1) * sizeof s->items[0]);
    s->count--;
    if (s->chosen >= s->count)
        s->chosen = s->count - 1;
    s->full = false;
}

static inline void todo_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct todo *s = state;
    if (m->msg == TODO_DRAFT) {
        /* the text box's text (the toolkit cut it to .max_length) */
        size_t n = m->text_len < TODO_TEXT - 1 ? m->text_len : TODO_TEXT - 1;
        if (m->text != NULL)
            memcpy(s->draft, m->text, n);
        s->draft[n] = '\0';
        if (m->value == KUI_EDIT_SUBMIT)
            todo_add(s);
        kui_undoable(app);
        return;
    }
    if (m->msg >= TODO_TOGGLE && m->msg < TODO_TOGGLE + TODO_ITEMS) {
        int32_t i = (int32_t)(m->msg - TODO_TOGGLE);
        if (i < s->count) {
            s->items[i].done = m->value != 0;
            kui_undoable(app);
        }
        return;
    }
    if (m->msg >= TODO_DELETE && m->msg < TODO_DELETE + TODO_ITEMS) {
        int32_t i = (int32_t)(m->msg - TODO_DELETE);
        if (i < s->count) {
            todo_delete(s, i);
            kui_undoable(app);
        }
        return;
    }
    switch (m->msg) {
    case TODO_ADD:
        todo_add(s);
        kui_undoable(app);
        break;
    case TODO_CHOOSE:
        if (m->value >= 0 && m->value < s->count)
            s->chosen = (int32_t)m->value;
        if (m->what == KUI_WHAT_ACTIVATE && s->chosen >= 0) {   /* Enter, a double-click */
            s->items[s->chosen].done = !s->items[s->chosen].done;
            kui_undoable(app);
        }
        break;
    case TODO_CLEAR_DONE:
        for (int32_t i = s->count - 1; i >= 0; i--)
            if (s->items[i].done)
                todo_delete(s, i);
        kui_undoable(app);
        break;
    case TODO_CLOSE:
        kui_quit(app, 0);
        break;
    case TODO_DELETE_CHOSEN:
        if (s->chosen >= 0 && s->chosen < s->count) {
            todo_delete(s, s->chosen);
            kui_undoable(app);
        }
        break;
    default:
        break;
    }
}

static inline void todo_start(struct todo *s)
{
    memset(s, 0, sizeof *s);
    s->chosen = -1;
}

/* ---------------------------------------------------- the self-tests -- */

/* Find an element of the last frame by its path of keys under the root. */
static inline kui_id example_id(const char *const *keys, int n)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (int i = 0; i < n; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}
#define EXAMPLE_ID(...) example_id((const char *const[]){ __VA_ARGS__ }, \
                                   sizeof (const char *const[]){ __VA_ARGS__ } / sizeof(char *))

/* Each returns 0, or the number of the first check that failed. */
static inline int counter_selftest_with(kui_view_fn view, void *user)
{
    struct counter s = { 0 };
    struct kui_app_def def = { .size = sizeof def, .title = "Counter", .state = &s,
                               .state_size = sizeof s, .view = view, .user = user,
                               .update = counter_update };
    kui_app *app = NULL;
    if (kui_app_create(&def, &app) != 0)
        return 1;
    int fail = 0;
    kui_ui *ui = kui_app_ui(app);
    kui_id add = EXAMPLE_ID("counter", "buttons", "add");
    kui_app_frame(app, 400, 300);
    for (int i = 0; i < 3 && fail == 0; i++) {          /* three clicks */
        if (kui_act(ui, add, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) != 0)
            fail = 2;
        kui_app_event(app, &(struct kui_event){ .size = sizeof(struct kui_event) });
        kui_app_frame(app, 400, 300);
    }
    if (fail == 0 && s.count != 3)
        fail = 3;
    if (fail == 0 && (kui_undo(app) != 0 || s.count != 2 || kui_redo(app) != 0 || s.count != 3))
        fail = 4;
    /* counting by itself: a timer, one a second */
    if (fail == 0) {
        kui_act(ui, EXAMPLE_ID("counter", "auto"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        kui_app_event(app, &(struct kui_event){ .size = sizeof(struct kui_event) });
        kui_app_tick(app, 1000);        /* one a second (a late tick: one) */
        kui_app_tick(app, 2000);
        if (s.timer == 0 || s.count != 5)
            fail = 5;
    }
    kui_app_destroy(app);
    return fail;
}

/* Both ways of writing the window: in C, and as the layout file (its
 * checks are numbered from 10). */
static inline int counter_selftest(void)
{
    int fail = counter_selftest_with(counter_view, NULL);
    if (fail != 0)
        return fail;
    kui_layout *layout = NULL;
    if (kui_layout_load(counter_layout_xml, sizeof counter_layout_xml - 1, &layout, NULL) != 0)
        return 10;
    char *saved = NULL;
    size_t length = 0;
    if (kui_layout_save(layout, &saved, &length) != 0 ||
        length != sizeof counter_layout_xml - 1 || memcmp(saved, counter_layout_xml, length) != 0)
        fail = 11;                      /* the file is already in canonical form */
    free(saved);
    if (fail == 0) {
        fail = counter_selftest_with(counter_layout_view, layout);
        if (fail != 0)
            fail += 10;
    }
    kui_layout_free(layout);
    return fail;
}

static inline int todo_selftest(void)
{
    static struct todo s;
    todo_start(&s);
    struct kui_app_def def = { .size = sizeof def, .title = "To do", .state = &s,
                               .state_size = sizeof s, .view = todo_view,
                               .update = todo_update };
    kui_app *app = NULL;
    if (kui_app_create(&def, &app) != 0)
        return 1;
    int fail = 0;
    kui_ui *ui = kui_app_ui(app);
    struct kui_event none = { .size = sizeof none };
    kui_id draft = EXAMPLE_ID("todo", "entry", "draft");
    static const char *const words[] = { "Buy milk", "Call Ana", "Fix the bike" };
    for (int i = 0; i < 3 && fail == 0; i++) {
        kui_app_frame(app, 480, 360);
        if (kui_act_text(ui, draft, words[i], strlen(words[i]), KUI_SOURCE_PERSON, 0) != 0)
            fail = 2;
        kui_app_event(app, &none);
        kui_app_frame(app, 480, 360);
        kui_act(ui, EXAMPLE_ID("todo", "entry", "add"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        kui_app_event(app, &none);
    }
    if (fail == 0 && (s.count != 3 || strcmp(s.items[2].text, "Fix the bike") != 0 ||
                      s.draft[0] != '\0'))
        fail = 3;
    /* tick one off, then undo it; delete one, undo that */
    kui_app_frame(app, 480, 360);
    kui_id items = EXAMPLE_ID("todo", "items");
    kui_id done1 = kui_child_id(kui_child_id(items, kui_key_n("item", 1)), kui_key("done"));
    if (fail == 0 && (kui_act(ui, done1, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) != 0 ||
                      (kui_app_event(app, &none), !s.items[1].done) || todo_left(&s) != 2))
        fail = 4;
    if (fail == 0 && (kui_undo(app) != 0 || s.items[1].done))
        fail = 5;
    kui_app_frame(app, 480, 360);
    kui_id del0 = kui_child_id(kui_child_id(items, kui_key_n("item", 0)), kui_key("delete"));
    if (fail == 0 && (kui_act(ui, del0, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) != 0 ||
                      (kui_app_event(app, &none), s.count != 2) ||
                      strcmp(s.items[0].text, "Call Ana") != 0))
        fail = 6;
    if (fail == 0 && (kui_undo(app) != 0 || s.count != 3 ||
                      strcmp(s.items[0].text, "Buy milk") != 0))
        fail = 7;
    /* TK3c: the Delete key's command takes the chosen item (the last added:
     * "Fix the bike") away, when the text box doesn't have the keys */
    kui_app_frame(app, 480, 360);
    s.chosen = 2;
    kui_act(ui, items, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    struct kui_event del = { .size = sizeof del, .kind = KUI_EV_KEY_DOWN,
                             .key = KUI_KEY_DELETE };
    if (fail == 0 && (kui_app_event(app, &del), s.count != 2 ||
                      strcmp(s.items[1].text, "Call Ana") != 0))
        fail = 8;
    /* ... and a tooltip shows once the pointer rests on Clear done */
    kui_app_frame(app, 480, 360);
    kui_app_tick(app, 10000);
    struct gfx_rect clear;
    if (fail == 0 && !kui_rect_of(ui, EXAMPLE_ID("todo", "footer", "clear"), &clear))
        fail = 9;
    struct kui_event move = { .size = sizeof move, .kind = KUI_EV_POINTER_MOVE,
                              .x = clear.x + 4, .y = clear.y + 4, .time_ms = 10000 };
    kui_app_event(app, &move);
    kui_app_frame(app, 480, 360);
    kui_app_tick(app, 10500);
    kui_app_frame(app, 480, 360);
    static char meaning[8192];
    kui_meaning(ui, meaning, sizeof meaning);
    if (fail == 0 && strstr(meaning, "name=\"Take the ticked items away\"") == NULL)
        fail = 10;
    kui_app_destroy(app);
    return fail;
}

#endif
