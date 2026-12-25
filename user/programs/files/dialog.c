/*
 * dialog.c - the explorer's modal boxes, as kui dialogs: messages ("3
 * files couldn't be copied: ..."), questions ("Delete these 12 files?")
 * and name entry (New folder, Rename).
 *
 * One box at a time, kept in the static `box` below (no memory is taken
 * when an "out of memory" message has to be shown). It is a layer of the
 * window (kui_dialog_open), so it works the same on the desktop and
 * standalone, and can't get lost behind another window. While it is
 * open it takes all keyboard and pointer input (kui keeps the rest of
 * the window out of reach): Enter picks the focused button - the first
 * one when the box opens, or OK from the text field - Esc closes the box
 * as its last button would, Tab moves between the field and the buttons.
 *
 * Each box opened gets a new key (`serial`), so kui starts it afresh:
 * the keyboard on its first control, nothing left from the box before.
 *
 * AGENTS. A box asking about what can't be undone (dialog_ask_danger:
 * delete for good, empty the Trash) has a red first button that only the
 * person may press (KUI_PERSON_ONLY): an agent's press is refused with
 * kui's reason. Esc and the other button stay open to anyone - saying no
 * is never dangerous. A question that loses nothing but is still the
 * person's to start (dialog_ask_person: opening many items at once) has
 * the same rule with the usual accent button.
 *
 * The look is kui's dialog (DEFAULT_LOOK batch 7): the title at the top,
 * the text in the secondary colour, the buttons in a row at the bottom
 * right, the default one in the accent - or red.
 */
#include "files.h"

#define BOX_W        440
#define BUTTON_W     110
#define BUTTON_H     32
#define FIELD_H      32
#define ERROR_H      36
#define MAX_BUTTONS  2

enum box_type { BOX_NONE, BOX_MESSAGE, BOX_ASK, BOX_INPUT };

static struct {
    enum box_type     type;
    unsigned          serial;           /* bumped by every open          */
    char              title[64];
    char              text[DIALOG_TEXT_MAX];
    char              buttons[MAX_BUTTONS][24];
    int               button_count;
    bool              danger;           /* the first button is red, the  */
                                        /* person's alone                */
    bool              person_only;      /* the first button is the       */
                                        /* person's alone (not red)      */
    dialog_done       done;
    char              field[DIALOG_FIELD_MAX];
    char              error[160];
    size_t            select_to;        /* chosen when the box opens     */
    bool              select_pending;
} box;

static void open_box(enum box_type type, const char *title, const char *text,
                     const char *yes, const char *no, dialog_done done)
{
    box.type = type;
    box.serial++;
    strlcpy(box.title, title, sizeof box.title);
    strlcpy(box.text, text != NULL ? text : "", sizeof box.text);
    box.button_count = 0;
    if (yes != NULL)
        strlcpy(box.buttons[box.button_count++], yes, sizeof box.buttons[0]);
    if (no != NULL)
        strlcpy(box.buttons[box.button_count++], no, sizeof box.buttons[0]);
    box.danger = false;
    box.person_only = false;
    box.done = done;
    box.field[0] = '\0';
    box.error[0] = '\0';
    box.select_pending = false;
}

void dialog_message(const char *title, const char *text)
{
    open_box(BOX_MESSAGE, title, text, "OK", NULL, NULL);
}

void dialog_ask(const char *title, const char *text, const char *yes, const char *no,
                dialog_done done)
{
    open_box(BOX_ASK, title, text, yes, no, done);
}

void dialog_ask_danger(const char *title, const char *text, const char *yes, const char *no,
                       dialog_done done)
{
    open_box(BOX_ASK, title, text, yes, no, done);
    box.danger = true;
}

void dialog_ask_person(const char *title, const char *text, const char *yes, const char *no,
                       dialog_done done)
{
    open_box(BOX_ASK, title, text, yes, no, done);
    box.person_only = true;
}

void dialog_input(const char *title, const char *prompt, const char *initial,
                  size_t select_to, dialog_done done)
{
    open_box(BOX_INPUT, title, prompt, "OK", "Cancel", done);
    strlcpy(box.field, initial != NULL ? initial : "", sizeof box.field);
    size_t length = strlen(box.field);
    box.select_to = select_to < length ? select_to : length;
    box.select_pending = true;
}

bool dialog_open(void)
{
    return box.type != BOX_NONE;
}

void dialog_set_error(const char *text)
{
    strlcpy(box.error, text, sizeof box.error);
}

void dialog_close(void)
{
    box.type = BOX_NONE;
    box.done = NULL;
}

const char *dialog_title(void)
{
    return box.type != BOX_NONE ? box.title : "";
}

const char *dialog_text(void)
{
    return box.type != BOX_NONE ? box.text : "";
}

/* Button b was picked (or Esc: the last). `done` decides whether the box
 * closes; it may open the next box itself (then that one stays). */
static void choose(int b)
{
    dialog_done done = box.done;
    unsigned serial = box.serial;
    char field[DIALOG_FIELD_MAX];
    strlcpy(field, box.field, sizeof field);
    bool close = true;
    if (done != NULL)
        close = done(b, box.type == BOX_INPUT ? field : NULL);
    if (close && box.serial == serial)
        box.type = BOX_NONE;
}

/* The ids, as dialog_view names them. */
static kui_id box_id(void)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key_n("dialog", box.serial));
}

kui_id dialog_field_id(void)
{
    return kui_child_id(box_id(), kui_key("field"));
}

kui_id dialog_button_id(int button)
{
    return kui_child_id(kui_child_id(box_id(), kui_key("buttons")),
                        kui_key_n("button", (uint64_t)button));
}

/* How tall a text is, wrapped to `w` points (the box fits its text). */
static int32_t wrapped_h(kui_ui *ui, const char *text, int32_t w)
{
    const struct gfx_font *f = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
    int32_t h = f != NULL ? gfx_text_wrapped_height(f, text, w) : 40;
    return h < 18 ? 18 : h;
}

void dialog_view(kui_ui *ui)
{
    if (box.type == BOX_NONE)
        return;
    int32_t fw = 0, fh = 0;
    kui_frame_points(ui, &fw, &fh);
    int32_t w = BOX_W < fw - 32 ? BOX_W : fw - 32;
    if (w < 200)
        w = 200;
    /* title 64, the gap 24, the buttons and the bottom: the rest is text */
    int32_t extra = box.type == BOX_INPUT ? FIELD_H + 12 + (box.error[0] ? ERROR_H : 0) : 0;
    int32_t fixed = 64 + 24 + BUTTON_H + 18 + extra;
    int32_t text_h = box.text[0] != '\0' ? wrapped_h(ui, box.text, w - 48) : 0;
    if (text_h > fh - 16 - fixed)
        text_h = fh - 16 - fixed > 18 ? fh - 16 - fixed : 18;   /* cut, not overflowing */
    int32_t h = fixed + text_h;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", box.serial), .msg = MSG_DIALOG,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(h), .name = box.title,
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 18 }),
                    box.title);
    if (box.text[0] != '\0')
        kui_text(ui, box.text, KUI_KEY("text"), .width = KUI_GROW,
                 .height = KUI_FIXED(text_h), .flags = KUI_WRAP | KUI_CLIP,
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
    if (box.type == BOX_INPUT) {
        kui_box(ui, .height = KUI_FIXED(12));
        kui_field(ui, box.field, KUI_KEY("field"), .msg = MSG_DIALOG_FIELD,
                  .max_length = sizeof box.field - 1, .width = KUI_GROW,
                  .height = KUI_FIXED(FIELD_H), .name = box.text[0] ? box.text : box.title);
        if (box.error[0] != '\0')
            kui_text(ui, box.error, KUI_KEY("error"), .width = KUI_GROW,
                     .height = KUI_FIXED(ERROR_H), .flags = KUI_WRAP | KUI_CLIP,
                     .color = KUI_TOKEN(KUI_C_DANGER), .name = "Problem");
    }
    kui_box(ui, .height = KUI_GROW);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(BUTTON_H), .gap = 8,
            .align_x = KUI_END) {
        for (int b = 0; b < box.button_count; b++) {
            bool first = b == 0;
            uint8_t variant = first && box.danger ? KUI_BUTTON_DANGER
                            : first ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL;
            kui_button(ui, box.buttons[b], KUI_KEY_N("button", (uint64_t)b),
                       .variant = variant, .msg = MSG_DIALOG_BUTTON, .value = b,
                       .width = KUI_FIXED(BUTTON_W), .height = KUI_FIXED(BUTTON_H),
                       .flags = first && (box.danger || box.person_only) ? KUI_PERSON_ONLY
                                                                        : 0);
        }
    }
    kui_close(ui);
    if (box.select_pending) {
        /* the name chosen (a rename: without its extension) */
        box.select_pending = false;
        kui_text_select(ui, dialog_field_id(), 0, (uint32_t)box.select_to);
    }
}

bool dialog_update(kui_app *kapp, const struct kui_msg *m)
{
    (void)kapp;
    switch (m->msg) {
    case MSG_DIALOG:
        /* Esc (or the window's close while it is up): as the last button */
        if (m->what == KUI_WHAT_CLOSE && box.type != BOX_NONE)
            choose(box.button_count > 0 ? box.button_count - 1 : 0);
        return true;
    case MSG_DIALOG_BUTTON:
        if (box.type != BOX_NONE && m->value >= 0 && m->value < box.button_count)
            choose((int)m->value);
        return true;
    case MSG_DIALOG_FIELD:
        if (box.type != BOX_INPUT)
            return true;
        if (m->text != NULL) {
            size_t n = m->text_len < sizeof box.field - 1 ? m->text_len : sizeof box.field - 1;
            memcpy(box.field, m->text, n);
            box.field[n] = '\0';
        }
        if (m->value == KUI_EDIT_CHANGED)
            box.error[0] = '\0';        /* typing again: the problem is gone */
        if (m->value == KUI_EDIT_SUBMIT)
            choose(0);                  /* Enter in the field: OK */
        return true;
    default:
        return false;
    }
}
