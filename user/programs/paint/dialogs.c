/*
 * dialogs.c - Paint's dialogs: message boxes, the "type a path" prompt,
 * and the three forms - Picture properties, Resize and skew, and Edit
 * colours.
 *
 * Only one dialog is open at a time, and while it is, it takes all the
 * keys and clicks (main.c sends them here first). A dialog never acts on
 * its own: dialog_key() and dialog_pointer() return the number of the
 * footer button that was chosen (0 = the first, usually OK), and main.c
 * reads the answer (dialog_text(), dialog_resize_values()...) and does
 * the work, knowing what the dialog was for from dialog_purpose(). If the
 * answer is no good, main.c calls dialog_set_error() and the dialog stays.
 *
 * A FORM is a list of controls with rectangles relative to the dialog's
 * top-left corner, so moving the dialog (the window was resized) is just
 * moving one rectangle:
 *
 *   label    plain text
 *   heading  a section's name, bold
 *   field    a one-line text field (look_field draws it)
 *   check    a check box; radio: one of a group
 *   action   a button inside the form ("Add to custom colours")
 *   sv/hue   the colour square (saturation across, value down) and the
 *            hue bar, for Edit colours
 *   swatch   a colour to click; preview: the new and the old colour
 *
 * Keyboard: Tab and Shift+Tab move between the controls and the footer
 * buttons, Space ticks a check box or presses a button, Enter presses the
 * default button (or the focused one) and Esc cancels.
 *
 * The state is one static struct (there is never more than one dialog),
 * and nothing here allocates memory, so nothing here can fail.
 */
#include "paint.h"

/* --------------------------------------------------------- text field -- */

static size_t field_prev(const struct text_field *f, size_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && ((uint8_t)f->text[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static size_t field_next(const struct text_field *f, size_t at)
{
    if (at >= f->length)
        return f->length;
    at++;
    while (at < f->length && ((uint8_t)f->text[at] & 0xC0) == 0x80)
        at++;
    return at;
}

void field_set(struct text_field *f, const char *text)
{
    strlcpy(f->text, text, sizeof f->text);
    f->length = strlen(f->text);
    f->cursor = f->length;
    f->anchor = 0;                      /* all selected: typing replaces it */
}

/* Remove the selection; true if there was one. */
static bool field_delete_selection(struct text_field *f)
{
    size_t a = f->anchor < f->cursor ? f->anchor : f->cursor;
    size_t b = f->anchor < f->cursor ? f->cursor : f->anchor;
    if (a == b)
        return false;
    memmove(f->text + a, f->text + b, f->length - b + 1);
    f->length -= b - a;
    f->cursor = f->anchor = a;
    return true;
}

/* Edit the field with one key; true if its text or cursor changed. */
bool field_key(struct text_field *f, const struct input_event *e)
{
    if (e->type != INPUT_EVENT_KEY || e->action == KEY_ACTION_RELEASE)
        return false;
    size_t old_cursor = f->cursor, old_anchor = f->anchor, old_length = f->length;
    bool shift = e->modifiers & MOD_SHIFT;
    bool ctrl = e->modifiers & MOD_CTRL;
    size_t to = f->cursor;
    bool move = true;
    switch (e->key) {
    case KEY_LEFT:  to = field_prev(f, f->cursor); break;
    case KEY_RIGHT: to = field_next(f, f->cursor); break;
    case KEY_HOME:  to = 0; break;
    case KEY_END:   to = f->length; break;
    default:        move = false; break;
    }
    if (move) {
        /* Without Shift, Left/Right on a selection go to its edge. */
        if (!shift && f->anchor != f->cursor && (e->key == KEY_LEFT || e->key == KEY_RIGHT))
            to = (e->key == KEY_LEFT) == (f->anchor < f->cursor) ? f->anchor : f->cursor;
        f->cursor = to;
        if (!shift)
            f->anchor = to;
    } else if (e->key == KEY_BACKSPACE || e->key == KEY_DELETE) {
        if (!field_delete_selection(f)) {
            size_t from = e->key == KEY_BACKSPACE ? field_prev(f, f->cursor) : f->cursor;
            size_t end = e->key == KEY_BACKSPACE ? f->cursor : field_next(f, f->cursor);
            if (end > from) {
                memmove(f->text + from, f->text + end, f->length - end + 1);
                f->length -= end - from;
                f->cursor = f->anchor = from;
            }
        }
    } else if (ctrl && (e->codepoint == 'a' || (e->codepoint == 0 && e->key == KEY_A))) {
        f->anchor = 0;
        f->cursor = f->length;
    } else if (e->codepoint >= 0x20 && e->codepoint != 0x7F && !ctrl &&
               !(e->modifiers & MOD_LEFT_ALT)) {
        /* A character (AltGr - the right Alt - is allowed: it types
         * characters like @ or { on many keyboards). */
        char bytes[8];
        size_t n = 0;
        if (e->accent != 0)
            n += gfx_utf8_encode(e->accent, bytes);
        n += gfx_utf8_encode(e->codepoint, bytes + n);
        size_t a = f->anchor < f->cursor ? f->anchor : f->cursor;
        size_t b = f->anchor < f->cursor ? f->cursor : f->anchor;
        if (f->length - (b - a) + n < sizeof f->text) {
            field_delete_selection(f);
            memmove(f->text + f->cursor + n, f->text + f->cursor, f->length - f->cursor + 1);
            memcpy(f->text + f->cursor, bytes, n);
            f->length += n;
            f->cursor += n;
            f->anchor = f->cursor;
        }
    }
    return f->cursor != old_cursor || f->anchor != old_anchor || f->length != old_length;
}

/* ------------------------------------------------------- the dialog -- */

#define DIALOG_PAD     22
#define DIALOG_TOP     20
#define DIALOG_FOOTER  70
#define BUTTON_W       96
#define BUTTON_H       LOOK_BUTTON_H
#define BUTTON_GAP     8
#define ICON_SIZE      40
#define SHADOW         24               /* how far the box's shadow reaches */
#define MAX_BUTTONS    3
#define MAX_CONTROLS   64

enum kind { KIND_NONE, KIND_MESSAGE, KIND_PROMPT, KIND_FORM };

enum control_kind {
    CTL_LABEL, CTL_HEADING, CTL_FIELD, CTL_CHECK, CTL_RADIO, CTL_ACTION,
    CTL_SV, CTL_HUE, CTL_SWATCH, CTL_PREVIEW,
};

/* What a control is for, so the forms can find their values. */
enum control_id {
    ID_NONE,
    ID_PATH,
    ID_WIDTH, ID_HEIGHT,                             /* properties          */
    ID_PERCENT, ID_PIXELS, ID_HORIZONTAL, ID_VERTICAL, ID_KEEP_RATIO,
    ID_SKEW_H, ID_SKEW_V,                            /* resize and skew     */
    ID_HUE, ID_SAT, ID_VAL, ID_RED, ID_GREEN, ID_BLUE, ID_HEX, ID_ADD_CUSTOM,
    ID_BASIC, ID_CUSTOM,                             /* + index: swatches   */
};

struct control {
    enum control_kind kind;
    enum control_id   id;
    int               index;            /* swatches: which colour          */
    struct gfx_rect   r;                /* relative to the dialog          */
    char              label[48];
    struct text_field field;
    const char       *accept;           /* fields: allowed characters      */
    size_t            max_length;
    bool              on;               /* checks and radios               */
};

static struct {
    enum kind     kind;
    enum purpose  purpose;
    struct gfx_rect rect;               /* in the window                   */
    int32_t       width, body;          /* body = height above the footer  */
    char          title[64];
    char          text[512];
    enum dialog_icon icon;
    const char   *buttons[MAX_BUTTONS];
    int           button_count, default_button, cancel;
    struct control controls[MAX_CONTROLS];
    int           count;
    int           focus;                /* < count: a control; else a button */
    int           hover, pressed;       /* the same numbering, or -1       */
    bool          selecting;            /* dragging in a field              */
    char          error[160];

    /* Resize and skew: the size it starts from. */
    int32_t       base_w, base_h;

    /* Edit colours. */
    int           which;
    struct hsv    hsv;
    uint32_t      rgb, original;
    bool          custom_changed;
    int           dragging;             /* CTL_SV or CTL_HUE being dragged, else -1 */
} d;

/* The number of a footer button in the focus / hover numbering. */
#define BUTTON_SLOT(i) (MAX_CONTROLS + (i))

static void damage_dialog(void)
{
    view_damage(gfx_rect_inset(d.rect, SHADOW));
}

static const struct gfx_font *title_font(void)
{
    return look_font(LOOK_FONT_MEDIUM);
}

static void open_common(enum purpose purpose, enum kind kind, const char *title,
                        const char *text)
{
    memset(&d, 0, sizeof d);
    d.kind = kind;
    d.purpose = purpose;
    d.hover = d.pressed = -1;
    d.dragging = -1;
    strlcpy(d.title, title, sizeof d.title);
    strlcpy(d.text, text, sizeof d.text);
    menu_close();
    toolbar_popup_close();
}

static void finish_open(void)
{
    dialog_layout();
    view_damage_all();                  /* everything behind gets dimmed */
}

static struct control *add(enum control_kind kind, enum control_id id, int32_t x, int32_t y,
                           int32_t w, int32_t h, const char *label)
{
    if (d.count >= MAX_CONTROLS)
        return &d.controls[MAX_CONTROLS - 1];   /* never happens: the forms are fixed */
    struct control *c = &d.controls[d.count++];
    memset(c, 0, sizeof *c);
    c->kind = kind;
    c->id = id;
    c->r = gfx_rect_make(x, y, w, h);
    if (label != NULL)
        strlcpy(c->label, label, sizeof c->label);
    c->max_length = FIELD_MAX - 1;
    return c;
}

static struct control *find(enum control_id id)
{
    for (int i = 0; i < d.count; i++)
        if (d.controls[i].id == id)
            return &d.controls[i];
    return NULL;
}

/* A label and a field on one row; returns the field. */
static struct control *labelled_field(enum control_id id, int32_t x, int32_t y,
                                      int32_t label_w, int32_t field_w, const char *label,
                                      const char *accept, size_t max_length)
{
    add(CTL_LABEL, ID_NONE, x, y, label_w, BUTTON_H, label);
    struct control *f = add(CTL_FIELD, id, x + label_w, y, field_w, BUTTON_H, NULL);
    f->accept = accept;
    f->max_length = max_length;
    return f;
}

static void set_number(enum control_id id, int64_t value)
{
    struct control *c = find(id);
    if (c == NULL)
        return;
    char text[24];
    snprintf(text, sizeof text, "%lld", (long long)value);
    field_set(&c->field, text);
}

/*
 * A whole number from a field: digits, an optional leading '-' and
 * spaces around. False for anything else (or a number too big to mean
 * anything here).
 */
static bool parse_number(const char *text, int64_t *out)
{
    while (*text == ' ')
        text++;
    bool negative = *text == '-';
    if (negative)
        text++;
    if (*text < '0' || *text > '9')
        return false;
    int64_t v = 0;
    while (*text >= '0' && *text <= '9') {
        v = v * 10 + (*text++ - '0');
        if (v > 1000000000)
            return false;
    }
    while (*text == ' ')
        text++;
    if (*text != '\0')
        return false;
    *out = negative ? -v : v;
    return true;
}

static bool field_number(enum control_id id, int64_t *out)
{
    struct control *c = find(id);
    return c != NULL && parse_number(c->field.text, out);
}

/* ------------------------------------------------- messages, prompt -- */

void dialog_message(enum purpose purpose, enum dialog_icon icon, const char *title,
                    const char *text, const char *const *buttons, int count, int focus,
                    int cancel)
{
    open_common(purpose, KIND_MESSAGE, title, text);
    d.icon = icon;
    if (count > MAX_BUTTONS)
        count = MAX_BUTTONS;
    if (count < 1) {
        static const char *const ok[] = { "OK" };
        buttons = ok;
        count = 1;
    }
    for (int i = 0; i < count; i++)
        d.buttons[i] = buttons[i];
    d.button_count = count;
    d.default_button = focus >= 0 && focus < count ? focus : 0;
    d.cancel = cancel >= 0 && cancel < count ? cancel : count - 1;
    d.focus = BUTTON_SLOT(d.default_button);
    d.width = 460;
    finish_open();
}

void dialog_prompt(enum purpose purpose, const char *title, const char *text,
                   const char *value)
{
    open_common(purpose, KIND_PROMPT, title, text);
    d.buttons[0] = "OK";
    d.buttons[1] = "Cancel";
    d.button_count = 2;
    d.cancel = 1;
    d.width = 480;
    int32_t y = DIALOG_TOP + title_font()->line_height + 12;
    add(CTL_LABEL, ID_NONE, DIALOG_PAD, y, d.width - 2 * DIALOG_PAD, 20, text);
    struct control *f = add(CTL_FIELD, ID_PATH, DIALOG_PAD, y + 26,
                            d.width - 2 * DIALOG_PAD, BUTTON_H, NULL);
    field_set(&f->field, value);
    /* Room for an error of up to two lines under the field. */
    d.body = y + 26 + BUTTON_H + 6 + 2 * fonts.ui->line_height;
    d.focus = 1;
    finish_open();
}

const char *dialog_text(void)
{
    struct control *c = find(ID_PATH);
    return c != NULL ? c->field.text : "";
}

/* -------------------------------------------- picture properties -- */

static void form_buttons(void)
{
    d.buttons[0] = "OK";
    d.buttons[1] = "Cancel";
    d.button_count = 2;
    d.default_button = 0;
    d.cancel = 1;
}

/* The first field (or control) gets the keyboard. */
static void focus_first_field(void)
{
    for (int i = 0; i < d.count; i++)
        if (d.controls[i].kind == CTL_FIELD) {
            d.focus = i;
            return;
        }
    d.focus = BUTTON_SLOT(0);
}

static void format_bytes(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024)
        snprintf(out, size, "%llu bytes", (unsigned long long)bytes);
    else if (bytes < 1024 * 1024)
        snprintf(out, size, "%llu KB", (unsigned long long)((bytes + 1023) / 1024));
    else
        snprintf(out, size, "%llu.%llu MB", (unsigned long long)(bytes / (1024 * 1024)),
                 (unsigned long long)(bytes % (1024 * 1024) * 10 / (1024 * 1024)));
}

void dialog_properties(void)
{
    open_common(PURPOSE_PROPERTIES, KIND_FORM, "Picture properties", "");
    form_buttons();
    d.width = 420;
    int32_t x = DIALOG_PAD, w = d.width - 2 * DIALOG_PAD;
    int32_t y = DIALOG_TOP + title_font()->line_height + 12;
    char line[160], size[40];

    snprintf(line, sizeof line, "File: %s",
             app.path[0] != '\0' ? path_base_name(app.path) : "Untitled (not saved)");
    add(CTL_LABEL, ID_NONE, x, y, w, 22, line);
    y += 22;
    if (app.file_size > 0) {
        format_bytes(app.file_size, size, sizeof size);
        snprintf(line, sizeof line, "Size on disk: %s", size);
    } else {
        format_bytes(picture_file_size(app.img.width, app.img.height, app.bits), size,
                     sizeof size);
        snprintf(line, sizeof line, "Size when saved: about %s", size);
    }
    add(CTL_LABEL, ID_NONE, x, y, w, 22, line);
    y += 22;
    snprintf(line, sizeof line, "Colours: %d-bit BMP", app.bits);
    add(CTL_LABEL, ID_NONE, x, y, w, 22, line);
    y += 34;

    add(CTL_HEADING, ID_NONE, x, y, w, 22, "Image size (pixels)");
    y += 30;
    labelled_field(ID_WIDTH, x, y, 70, 100, "Width", "0123456789", 6);
    labelled_field(ID_HEIGHT, x + 200, y, 70, 100, "Height", "0123456789", 6);
    set_number(ID_WIDTH, app.img.width);
    set_number(ID_HEIGHT, app.img.height);
    y += BUTTON_H + 8;
    snprintf(line, sizeof line, "At most %d pixels a side, %u million in all.",
             PAINT_MAX_SIDE, PAINT_MAX_PIXELS / (1024 * 1024));
    add(CTL_LABEL, ID_NONE, x, y, w, 20, line);
    y += 24;
    d.body = y + fonts.ui->line_height + 4;          /* + room for an error */
    focus_first_field();
    finish_open();
}

/* A size the picture can have, or an error for the user. */
static bool check_size(int64_t w, int64_t h, char *error, size_t size)
{
    int err = image_size_ok(w, h);
    if (err == -EINVAL) {
        snprintf(error, size, "The width and height must be at least 1 pixel.");
        return false;
    }
    if (err < 0) {
        snprintf(error, size, "That is too big: at most %d pixels a side and %u million "
                 "pixels in all.", PAINT_MAX_SIDE, PAINT_MAX_PIXELS / (1024 * 1024));
        return false;
    }
    return true;
}

bool dialog_properties_values(int32_t *width, int32_t *height)
{
    int64_t w, h;
    if (!field_number(ID_WIDTH, &w) || !field_number(ID_HEIGHT, &h)) {
        dialog_set_error("Type the width and height as whole numbers.");
        return false;
    }
    char error[160];
    if (!check_size(w, h, error, sizeof error)) {
        dialog_set_error(error);
        return false;
    }
    *width = (int32_t)w;
    *height = (int32_t)h;
    return true;
}

/* ----------------------------------------------- resize and skew -- */

static bool percent_mode(void)
{
    struct control *c = find(ID_PERCENT);
    return c != NULL && c->on;
}

/* Fill the size fields for the mode: 100 % or the size in pixels. */
static void resize_reset_fields(void)
{
    if (percent_mode()) {
        set_number(ID_HORIZONTAL, 100);
        set_number(ID_VERTICAL, 100);
    } else {
        set_number(ID_HORIZONTAL, d.base_w);
        set_number(ID_VERTICAL, d.base_h);
    }
}

void dialog_resize(void)
{
    open_common(PURPOSE_RESIZE, KIND_FORM, "Resize and skew", "");
    form_buttons();
    struct gfx_rect sel = tools_selection_rect();
    if (tools_has_selection() && sel.w > 0 && sel.h > 0) {
        d.base_w = sel.w;
        d.base_h = sel.h;
    } else {
        d.base_w = app.img.width;
        d.base_h = app.img.height;
    }
    d.width = 400;
    int32_t x = DIALOG_PAD, w = d.width - 2 * DIALOG_PAD;
    int32_t y = DIALOG_TOP + title_font()->line_height + 8;
    char line[96];
    snprintf(line, sizeof line, "%s is %d x %d pixels.",
             tools_has_selection() ? "The selection" : "The picture", d.base_w, d.base_h);
    add(CTL_LABEL, ID_NONE, x, y, w, 22, line);
    y += 30;

    add(CTL_HEADING, ID_NONE, x, y, 80, 24, "Resize");
    add(CTL_RADIO, ID_PERCENT, x + 90, y, 120, 24, "Percentage")->on = true;
    add(CTL_RADIO, ID_PIXELS, x + 220, y, 100, 24, "Pixels");
    y += 32;
    labelled_field(ID_HORIZONTAL, x, y, 90, 90, "Horizontal", "0123456789", 6);
    labelled_field(ID_VERTICAL, x + 190, y, 76, 90, "Vertical", "0123456789", 6);
    y += BUTTON_H + 8;
    add(CTL_CHECK, ID_KEEP_RATIO, x, y, 200, 24, "Keep aspect ratio")->on = true;
    y += 38;

    add(CTL_HEADING, ID_NONE, x, y, w, 24, "Skew (degrees)");
    y += 30;
    labelled_field(ID_SKEW_H, x, y, 90, 90, "Horizontal", "-0123456789", 4);
    labelled_field(ID_SKEW_V, x + 190, y, 76, 90, "Vertical", "-0123456789", 4);
    set_number(ID_SKEW_H, 0);
    set_number(ID_SKEW_V, 0);
    y += BUTTON_H + 10;
    d.body = y + 2 * fonts.ui->line_height;
    resize_reset_fields();
    focus_first_field();
    finish_open();
}

/* With "Keep aspect ratio", typing one size sets the other. */
static void resize_follow(enum control_id edited)
{
    struct control *keep = find(ID_KEEP_RATIO);
    if (keep == NULL || !keep->on)
        return;
    int64_t v;
    if (!field_number(edited, &v))
        return;
    enum control_id other = edited == ID_HORIZONTAL ? ID_VERTICAL : ID_HORIZONTAL;
    int64_t result = v;
    if (!percent_mode()) {
        int64_t from = edited == ID_HORIZONTAL ? d.base_w : d.base_h;
        int64_t to = edited == ID_HORIZONTAL ? d.base_h : d.base_w;
        result = (v * to + from / 2) / from;
        if (result < 1 && v > 0)
            result = 1;
    }
    struct control *o = find(other);
    if (o == NULL)
        return;
    char text[24];
    snprintf(text, sizeof text, "%lld", (long long)result);
    strlcpy(o->field.text, text, sizeof o->field.text);
    o->field.length = o->field.cursor = o->field.anchor = strlen(o->field.text);
}

bool dialog_resize_values(int32_t *width, int32_t *height, int32_t *skew_h, int32_t *skew_v,
                          char *error, size_t error_size)
{
    int64_t h, v, sh, sv;
    if (!field_number(ID_HORIZONTAL, &h) || !field_number(ID_VERTICAL, &v)) {
        snprintf(error, error_size, "Type the new size as whole numbers.");
        dialog_set_error(error);
        return false;
    }
    if (!field_number(ID_SKEW_H, &sh) || !field_number(ID_SKEW_V, &sv)) {
        snprintf(error, error_size, "Type the skew as whole numbers of degrees.");
        dialog_set_error(error);
        return false;
    }
    if (sh < -89 || sh > 89 || sv < -89 || sv > 89) {
        snprintf(error, error_size, "The skew must be between -89 and 89 degrees.");
        dialog_set_error(error);
        return false;
    }
    if (percent_mode()) {
        if (h < 1 || v < 1 || h > 100000 || v > 100000) {
            snprintf(error, error_size, "The percentages must be at least 1.");
            dialog_set_error(error);
            return false;
        }
        h = (d.base_w * h + 50) / 100;
        v = (d.base_h * v + 50) / 100;
        if (h < 1) h = 1;
        if (v < 1) v = 1;
    }
    if (!check_size(h, v, error, error_size)) {
        dialog_set_error(error);
        return false;
    }
    *width = (int32_t)h;
    *height = (int32_t)v;
    *skew_h = (int32_t)sh;
    *skew_v = (int32_t)sv;
    return true;
}

/* ---------------------------------------------------- edit colours -- */

/*
 *   Basic colours                       +-------------------+ +--+
 *   [][][][][][][][][][]                |  the colour       | |  |
 *   [][][][][][][][][][]                |  square: S across | |hue
 *   Custom colours                      |  V down           | |  |
 *   [][][][][][][][][][]                +-------------------+ +--+
 *   Hue [  ] Sat [  ] Val [  ]          [ new    |   old   ]
 *   Red [  ] Grn [  ] Blu [  ]
 *   Hex [       ]
 *   [Add to custom colours]                       [ OK ] [Cancel]
 */
#define SWATCH      26
#define SWATCH_STEP 30
#define SV_SIZE     220
#define HUE_W       22

static uint32_t sv_pixels[SV_SIZE * SV_SIZE];
static float    sv_hue = -1.0f;              /* the hue sv_pixels was made for */
static uint32_t hue_pixels[SV_SIZE * HUE_W];
static bool     hue_ready;

/* Show the colour in every field except the one being typed in. */
static void colors_fill_fields(enum control_id except)
{
    uint32_t r = (d.rgb >> 16) & 0xFF, g = (d.rgb >> 8) & 0xFF, b = d.rgb & 0xFF;
    const struct { enum control_id id; int64_t value; } values[] = {
        { ID_HUE, (int64_t)(d.hsv.h + 0.5f) % 360 },
        { ID_SAT, (int64_t)(d.hsv.s * 100.0f + 0.5f) },
        { ID_VAL, (int64_t)(d.hsv.v * 100.0f + 0.5f) },
        { ID_RED, r }, { ID_GREEN, g }, { ID_BLUE, b },
    };
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++)
        if (values[i].id != except)
            set_number(values[i].id, values[i].value);
    if (except != ID_HEX) {
        char hex[8];
        color_to_hex(d.rgb, hex);
        struct control *c = find(ID_HEX);
        if (c != NULL)
            field_set(&c->field, hex);
    }
}

/* A new colour (from the square, a swatch...): keep its HSV as given so
 * dragging through grey does not lose the hue. */
static void colors_set_hsv(struct hsv hsv, enum control_id except)
{
    d.hsv = hsv;
    d.rgb = color_from_hsv(hsv);
    colors_fill_fields(except);
    damage_dialog();
}

static void colors_set_rgb(uint32_t rgb, enum control_id except)
{
    d.rgb = gfx_rgb((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
    struct hsv hsv = color_to_hsv(d.rgb);
    if (hsv.s <= 0.0f)
        hsv.h = d.hsv.h;                /* grey: keep the hue the user had */
    d.hsv = hsv;
    colors_fill_fields(except);
    damage_dialog();
}

void dialog_colors(int which)
{
    open_common(PURPOSE_COLORS, KIND_FORM, which == 0 ? "Edit colour 1" : "Edit colour 2",
                "");
    form_buttons();
    d.which = which == 0 ? 0 : 1;
    d.width = 2 * DIALOG_PAD + 10 * SWATCH_STEP + 24 + SV_SIZE + 10 + HUE_W;
    int32_t x = DIALOG_PAD, top = DIALOG_TOP + title_font()->line_height + 12;
    int32_t y = top;

    add(CTL_HEADING, ID_NONE, x, y, 10 * SWATCH_STEP, 20, "Basic colours");
    y += 24;
    for (int i = 0; i < PALETTE_COUNT; i++)
        add(CTL_SWATCH, ID_BASIC, x + (i % 10) * SWATCH_STEP, y + (i / 10) * SWATCH_STEP,
            SWATCH, SWATCH, NULL)->index = i;
    y += ((PALETTE_COUNT + 9) / 10) * SWATCH_STEP + 8;
    add(CTL_HEADING, ID_NONE, x, y, 10 * SWATCH_STEP, 20, "Custom colours");
    y += 24;
    for (int i = 0; i < CUSTOM_COUNT; i++)
        add(CTL_SWATCH, ID_CUSTOM, x + i * SWATCH_STEP, y, SWATCH, SWATCH, NULL)->index = i;
    y += SWATCH_STEP + 12;

    static const char digits[] = "0123456789";
    labelled_field(ID_HUE, x, y, 40, 56, "Hue", digits, 3);
    labelled_field(ID_SAT, x + 104, y, 40, 56, "Sat", digits, 3);
    labelled_field(ID_VAL, x + 208, y, 40, 56, "Val", digits, 3);
    y += BUTTON_H + 8;
    labelled_field(ID_RED, x, y, 40, 56, "Red", digits, 3);
    labelled_field(ID_GREEN, x + 104, y, 40, 56, "Grn", digits, 3);
    labelled_field(ID_BLUE, x + 208, y, 40, 56, "Blu", digits, 3);
    y += BUTTON_H + 8;
    labelled_field(ID_HEX, x, y, 40, 100, "Hex", "#0123456789abcdefABCDEF", 7);
    y += BUTTON_H + 8;

    int32_t right = x + 10 * SWATCH_STEP + 24;
    add(CTL_SV, ID_NONE, right, top, SV_SIZE, SV_SIZE, NULL);
    add(CTL_HUE, ID_NONE, right + SV_SIZE + 10, top, HUE_W, SV_SIZE, NULL);
    add(CTL_PREVIEW, ID_NONE, right, top + SV_SIZE + 12, SV_SIZE + 10 + HUE_W, 36, NULL);
    int32_t bottom = top + SV_SIZE + 12 + 36 + 8;
    if (y < bottom)
        y = bottom;
    d.body = y + fonts.ui->line_height + 4;
    /* "Add to custom colours" sits on the footer's row, at the left. */
    add(CTL_ACTION, ID_ADD_CUSTOM, x, d.body + DIALOG_FOOTER - DIALOG_PAD - BUTTON_H,
        look_button_width("Add to custom colours"), BUTTON_H, "Add to custom colours");

    d.original = app.color[d.which];
    d.hsv.h = 0.0f;
    colors_set_rgb(d.original, ID_NONE);
    focus_first_field();
    finish_open();
}

uint32_t dialog_colors_value(void)
{
    return d.rgb;
}

bool dialog_colors_add_custom(void)
{
    return d.custom_changed;
}

int dialog_colors_which(void)
{
    return d.which;
}

/* Typing in a colour field: use the colour once the text makes sense. */
static void colors_field_changed(const struct control *c)
{
    if (c->id == ID_HEX) {
        uint32_t rgb;
        if (color_from_hex(c->field.text, &rgb))
            colors_set_rgb(rgb, ID_HEX);
        return;
    }
    int64_t v;
    if (!parse_number(c->field.text, &v))
        return;
    struct hsv hsv = d.hsv;
    uint32_t r = (d.rgb >> 16) & 0xFF, g = (d.rgb >> 8) & 0xFF, b = d.rgb & 0xFF;
    switch (c->id) {
    case ID_HUE:   if (v > 359) return; hsv.h = (float)v; colors_set_hsv(hsv, c->id); return;
    case ID_SAT:   if (v > 100) return; hsv.s = (float)v / 100.0f; colors_set_hsv(hsv, c->id); return;
    case ID_VAL:   if (v > 100) return; hsv.v = (float)v / 100.0f; colors_set_hsv(hsv, c->id); return;
    case ID_RED:   if (v > 255) return; r = (uint32_t)v; break;
    case ID_GREEN: if (v > 255) return; g = (uint32_t)v; break;
    case ID_BLUE:  if (v > 255) return; b = (uint32_t)v; break;
    default:       return;
    }
    colors_set_rgb(gfx_rgb(r, g, b), c->id);
}

/* The colour square and hue bar under the pointer. */
static void colors_drag(const struct control *c, int32_t x, int32_t y)
{
    struct gfx_rect r = gfx_rect_make(d.rect.x + c->r.x, d.rect.y + c->r.y, c->r.w, c->r.h);
    float fx = (float)(x - r.x) / (float)(r.w - 1);
    float fy = (float)(y - r.y) / (float)(r.h - 1);
    if (fx < 0.0f) fx = 0.0f;
    if (fx > 1.0f) fx = 1.0f;
    if (fy < 0.0f) fy = 0.0f;
    if (fy > 1.0f) fy = 1.0f;
    struct hsv hsv = d.hsv;
    if (c->kind == CTL_SV) {
        hsv.s = fx;
        hsv.v = 1.0f - fy;
    } else {
        hsv.h = fy * 359.0f;
    }
    colors_set_hsv(hsv, ID_NONE);
}

static void colors_add_custom(void)
{
    if (app.custom_count < CUSTOM_COUNT) {
        app.custom[app.custom_count++] = d.rgb;
    } else {
        /* Full: the oldest goes. */
        memmove(app.custom, app.custom + 1, (CUSTOM_COUNT - 1) * sizeof app.custom[0]);
        app.custom[CUSTOM_COUNT - 1] = d.rgb;
    }
    d.custom_changed = true;
    damage_dialog();
}

static void paint_sv(struct gfx_surface *s, struct gfx_rect r)
{
    if (sv_hue != d.hsv.h) {
        for (int32_t y = 0; y < SV_SIZE; y++)
            for (int32_t x = 0; x < SV_SIZE; x++)
                sv_pixels[y * SV_SIZE + x] = color_from_hsv((struct hsv){
                    d.hsv.h, (float)x / (SV_SIZE - 1), 1.0f - (float)y / (SV_SIZE - 1) });
        sv_hue = d.hsv.h;
    }
    struct gfx_surface src;
    gfx_surface_init(&src, sv_pixels, SV_SIZE, SV_SIZE, SV_SIZE);
    gfx_blit(s, r.x, r.y, &src, gfx_surface_rect(&src));
    /* The marker: a ring that shows on light and dark. */
    float cx = (float)r.x + d.hsv.s * (SV_SIZE - 1) + 0.5f;
    float cy = (float)r.y + (1.0f - d.hsv.v) * (SV_SIZE - 1) + 0.5f;
    gfx_draw_circle(s, cx, cy, 6.0f, 3.0f, gfx_rgb(0, 0, 0));
    gfx_draw_circle(s, cx, cy, 6.0f, 1.5f, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_rect(s, gfx_rect_inset(r, 1), 1, LOOK_FIELD_BORDER);
}

static void paint_hue(struct gfx_surface *s, struct gfx_rect r)
{
    if (!hue_ready) {
        for (int32_t y = 0; y < SV_SIZE; y++) {
            uint32_t c = color_from_hsv((struct hsv){ (float)y * 359.0f / (SV_SIZE - 1),
                                                      1.0f, 1.0f });
            for (int32_t x = 0; x < HUE_W; x++)
                hue_pixels[y * HUE_W + x] = c;
        }
        hue_ready = true;
    }
    struct gfx_surface src;
    gfx_surface_init(&src, hue_pixels, HUE_W, SV_SIZE, HUE_W);
    gfx_blit(s, r.x, r.y, &src, gfx_surface_rect(&src));
    int32_t y = r.y + (int32_t)(d.hsv.h / 359.0f * (SV_SIZE - 1) + 0.5f);
    gfx_fill_rect(s, gfx_rect_make(r.x - 3, y - 2, r.w + 6, 5), gfx_rgb(0, 0, 0));
    gfx_fill_rect(s, gfx_rect_make(r.x - 2, y - 1, r.w + 4, 3), gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_rect(s, gfx_rect_inset(r, 1), 1, LOOK_FIELD_BORDER);
}

/* ------------------------------------------------------- the frame -- */

void dialog_close(void)
{
    if (d.kind == KIND_NONE)
        return;
    d.kind = KIND_NONE;
    d.purpose = PURPOSE_NONE;
    view_damage_all();
}

bool dialog_open(void)
{
    return d.kind != KIND_NONE;
}

enum purpose dialog_purpose(void)
{
    return d.kind == KIND_NONE ? PURPOSE_NONE : d.purpose;
}

void dialog_set_error(const char *error)
{
    strlcpy(d.error, error, sizeof d.error);
    damage_dialog();
}

static int32_t message_text_x(void)
{
    return DIALOG_PAD + ICON_SIZE + 16;
}

void dialog_layout(void)
{
    if (d.kind == KIND_NONE)
        return;
    int32_t w = d.width;
    if (w > app.view.width - 16)
        w = app.view.width - 16;
    if (w < 200)
        w = 200;
    if (d.kind == KIND_MESSAGE) {
        int32_t text_w = w - DIALOG_PAD - message_text_x();
        int32_t text_h = gfx_text_wrapped_height(fonts.ui, d.text, text_w);
        d.body = DIALOG_TOP + title_font()->line_height + 8 + text_h;
        if (d.body < DIALOG_TOP + ICON_SIZE)
            d.body = DIALOG_TOP + ICON_SIZE;
    }
    d.rect.w = w;
    d.rect.h = d.body + DIALOG_FOOTER;
    d.rect.x = (app.view.width - d.rect.w) / 2;
    d.rect.y = (app.view.height - d.rect.h) / 2;
    if (d.rect.y < 4)
        d.rect.y = 4;
    if (d.rect.x < 0)
        d.rect.x = 0;
}

static struct gfx_rect control_rect(const struct control *c)
{
    return gfx_rect_make(d.rect.x + c->r.x, d.rect.y + c->r.y, c->r.w, c->r.h);
}

static struct gfx_rect button_rect(int i)
{
    int32_t total = d.button_count * BUTTON_W + (d.button_count - 1) * BUTTON_GAP;
    int32_t x = d.rect.x + d.rect.w - DIALOG_PAD - total + i * (BUTTON_W + BUTTON_GAP);
    int32_t y = d.rect.y + d.rect.h - DIALOG_PAD - BUTTON_H;
    return gfx_rect_make(x, y, BUTTON_W, BUTTON_H);
}

static unsigned slot_flags(int slot)
{
    return (d.hover == slot ? LOOK_HOT : 0) |
           (d.pressed == slot && d.hover == slot ? LOOK_DOWN : 0) |
           (d.focus == slot ? LOOK_FOCUS : 0);
}

/* A check box or a radio button and its label. */
static void paint_choice(struct gfx_surface *s, const struct control *c, int slot)
{
    struct gfx_rect r = control_rect(c);
    unsigned flags = slot_flags(slot);
    int32_t box = 18, by = r.y + (r.h - box) / 2;
    struct gfx_rect b = gfx_rect_make(r.x, by, box, box);
    int32_t radius = c->kind == CTL_RADIO ? box / 2 : 4;
    if (c->on) {
        gfx_fill_round_rect(s, b, radius, (flags & LOOK_HOT) ? LOOK_ACCENT_HOVER : LOOK_ACCENT);
        if (c->kind == CTL_RADIO)
            gfx_fill_circle(s, (float)b.x + box / 2.0f, (float)b.y + box / 2.0f, 4.0f,
                            LOOK_TEXT);
        else
            look_check(s, (float)b.x + box / 2.0f, (float)b.y + box / 2.0f, LOOK_TEXT);
    } else {
        gfx_fill_round_rect(s, b, radius, LOOK_FIELD);
        gfx_draw_round_rect(s, b, radius, 1,
                            (flags & LOOK_HOT) ? LOOK_TEXT_2 : LOOK_FIELD_BORDER);
    }
    if (flags & LOOK_FOCUS)
        look_focus_ring(s, gfx_rect_inset(b, 2), radius + 2);
    gfx_draw_text_in(s, fonts.ui, gfx_rect_make(r.x + box + 8, r.y, r.w - box - 8, r.h),
                     c->label, GFX_ALIGN_LEFT, LOOK_TEXT);
}

static void paint_control(struct gfx_surface *s, const struct control *c, int slot)
{
    struct gfx_rect r = control_rect(c);
    switch (c->kind) {
    case CTL_LABEL:
        gfx_draw_text_in(s, fonts.ui, r, c->label, GFX_ALIGN_LEFT, LOOK_TEXT_2);
        break;
    case CTL_HEADING:
        gfx_draw_text_in(s, fonts.bold, r, c->label, GFX_ALIGN_LEFT, LOOK_TEXT);
        break;
    case CTL_FIELD:
        look_field(s, r, c->field.text, c->field.length,
                   d.focus == slot ? c->field.cursor : c->field.length,
                   d.focus == slot ? c->field.anchor : c->field.length, NULL,
                   d.focus == slot ? LOOK_FOCUS : 0);
        break;
    case CTL_CHECK:
    case CTL_RADIO:
        paint_choice(s, c, slot);
        break;
    case CTL_ACTION:
        look_button(s, r, c->label, LOOK_BUTTON_NORMAL, slot_flags(slot));
        if (d.focus == slot)
            look_focus_ring(s, r, LOOK_RADIUS);
        break;
    case CTL_SV:
        paint_sv(s, r);
        break;
    case CTL_HUE:
        paint_hue(s, r);
        break;
    case CTL_SWATCH: {
        bool custom = c->id == ID_CUSTOM;
        bool empty = custom && c->index >= app.custom_count;
        uint32_t color = custom ? app.custom[c->index] : palette[c->index];
        if (empty) {
            gfx_draw_round_rect(s, r, 4, 1, LOOK_FIELD_BORDER);
        } else {
            gfx_fill_round_rect(s, r, 4, color);
            gfx_draw_round_rect(s, r, 4, 1, LOOK_CARD_BORDER);
            if (color == d.rgb)
                gfx_draw_round_rect(s, gfx_rect_inset(r, 2), 6, 2, LOOK_ACCENT);
            else if (d.hover == slot)
                gfx_draw_round_rect(s, gfx_rect_inset(r, 1), 5, 1, LOOK_TEXT);
        }
        break;
    }
    case CTL_PREVIEW: {
        int32_t half = r.w / 2;
        gfx_fill_rect(s, gfx_rect_make(r.x, r.y, half, r.h), d.rgb);
        gfx_fill_rect(s, gfx_rect_make(r.x + half, r.y, r.w - half, r.h), d.original);
        gfx_draw_rect(s, r, 1, LOOK_FIELD_BORDER);
        /* The labels in black or white, whichever shows. */
        struct hsv n = color_to_hsv(d.rgb), o = color_to_hsv(d.original);
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x, r.y, half, r.h), "New",
                         GFX_ALIGN_CENTER, n.v > 0.6f && n.s < 0.6f ? 0xFF000000 : LOOK_TEXT);
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x + half, r.y, r.w - half, r.h),
                         "Current", GFX_ALIGN_CENTER,
                         o.v > 0.6f && o.s < 0.6f ? 0xFF000000 : LOOK_TEXT);
        break;
    }
    }
}

void dialog_paint(struct gfx_surface *s, struct gfx_rect clip)
{
    if (d.kind == KIND_NONE)
        return;
    /* What is behind is dimmed (it was painted under us, this frame). */
    look_dim(s, clip);
    struct gfx_rect r = d.rect;
    if (gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, SHADOW), clip)))
        return;
    look_dialog(s, r, NULL);

    int32_t x = r.x + (d.kind == KIND_MESSAGE ? message_text_x() : DIALOG_PAD);
    int32_t y = r.y + DIALOG_TOP;
    const struct gfx_font *tf = title_font();
    gfx_draw_text_fit(s, tf, x, y, d.title, r.x + r.w - DIALOG_PAD - x, LOOK_TEXT);
    y += tf->line_height;

    if (d.kind == KIND_MESSAGE) {
        static const enum look_badge badges[] = {
            [ICON_INFO] = LOOK_BADGE_INFO, [ICON_WARNING] = LOOK_BADGE_WARNING,
            [ICON_ERROR] = LOOK_BADGE_ERROR, [ICON_QUESTION] = LOOK_BADGE_QUESTION,
        };
        look_badge(s, r.x + DIALOG_PAD, r.y + DIALOG_TOP, ICON_SIZE, badges[d.icon]);
        int32_t text_w = r.x + r.w - DIALOG_PAD - x;
        gfx_draw_text_wrapped(s, fonts.ui, gfx_rect_make(x, y + 8, text_w, d.body),
                              d.text, GFX_ALIGN_LEFT, LOOK_TEXT_2);
    }
    for (int i = 0; i < d.count; i++)
        paint_control(s, &d.controls[i], i);

    /* The error, just above the footer (a prompt: under its field). */
    if (d.error[0] != '\0') {
        int32_t ey = r.y + d.body - 2 * fonts.ui->line_height;
        struct control *path = find(ID_PATH);
        if (path != NULL)
            ey = control_rect(path).y + BUTTON_H + 6;
        gfx_draw_text_wrapped(s, fonts.ui,
                              gfx_rect_make(r.x + DIALOG_PAD, ey, r.w - 2 * DIALOG_PAD,
                                            2 * fonts.ui->line_height),
                              d.error, GFX_ALIGN_LEFT, COLOR_ERROR);
    }

    /* The buttons; the one Enter presses is the accent-coloured one. */
    for (int i = 0; i < d.button_count; i++) {
        int slot = BUTTON_SLOT(i);
        look_button(s, button_rect(i), d.buttons[i],
                    i == d.default_button ? LOOK_BUTTON_PRIMARY : LOOK_BUTTON_NORMAL,
                    slot_flags(slot));
        if (d.focus == slot && i != d.default_button)
            look_focus_ring(s, button_rect(i), LOOK_RADIUS);
    }
}

/* ------------------------------------------------------------ input -- */

static bool focusable(const struct control *c)
{
    return c->kind == CTL_FIELD || c->kind == CTL_CHECK || c->kind == CTL_RADIO ||
           c->kind == CTL_ACTION;
}

/* Tab order: the controls as added, then the footer buttons. */
static void move_focus(bool back)
{
    int total = d.count + d.button_count;
    int at = d.focus >= MAX_CONTROLS ? d.count + (d.focus - MAX_CONTROLS) : d.focus;
    for (int step = 0; step < total; step++) {
        at = (at + (back ? total - 1 : 1)) % total;
        if (at >= d.count) {
            d.focus = BUTTON_SLOT(at - d.count);
            break;
        }
        if (focusable(&d.controls[at])) {
            d.focus = at;
            struct control *c = &d.controls[at];
            if (c->kind == CTL_FIELD) {          /* select it all, to retype */
                c->field.anchor = 0;
                c->field.cursor = c->field.length;
            }
            break;
        }
    }
    damage_dialog();
}

/* A check box was ticked or a radio chosen. */
static void choose(struct control *c)
{
    if (c->kind == CTL_CHECK) {
        c->on = !c->on;
        if (c->id == ID_KEEP_RATIO && c->on)
            resize_follow(ID_HORIZONTAL);
    } else if (c->kind == CTL_RADIO && !c->on) {
        for (int i = 0; i < d.count; i++)
            if (d.controls[i].kind == CTL_RADIO)
                d.controls[i].on = &d.controls[i] == c;
        resize_reset_fields();
    }
    d.error[0] = '\0';
    damage_dialog();
}

static void activate(struct control *c)
{
    if (c->id == ID_ADD_CUSTOM)
        colors_add_custom();
}

/* A field's text changed: the forms that react to typing. */
static void field_changed(struct control *c)
{
    d.error[0] = '\0';
    if (c->id == ID_HORIZONTAL || c->id == ID_VERTICAL)
        resize_follow(c->id);
    else if (d.purpose == PURPOSE_COLORS)
        colors_field_changed(c);
    damage_dialog();
}

/* Only the characters a field takes (numbers: digits). */
static bool accepts(const struct control *c, const struct input_event *e)
{
    if (e->codepoint < 0x20 || e->codepoint == 0x7F || (e->modifiers & MOD_CTRL))
        return true;                        /* editing keys, not characters */
    if (c->accept != NULL &&
        (e->codepoint > 0x7F || strchr(c->accept, (int)e->codepoint) == NULL))
        return false;
    size_t a = c->field.anchor < c->field.cursor ? c->field.anchor : c->field.cursor;
    size_t b = c->field.anchor < c->field.cursor ? c->field.cursor : c->field.anchor;
    return c->field.length - (b - a) < c->max_length;
}

int dialog_key(const struct input_event *e)
{
    if (d.kind == KIND_NONE || e->action == KEY_ACTION_RELEASE)
        return -1;
    if (e->key == KEY_ESCAPE)
        return d.cancel;
    struct control *c = d.focus < d.count ? &d.controls[d.focus] : NULL;
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        if (d.focus >= MAX_CONTROLS)
            return d.focus - MAX_CONTROLS;
        if (c != NULL && c->kind == CTL_ACTION) {
            activate(c);
            return -1;
        }
        return d.default_button;
    }
    if (e->key == KEY_TAB) {
        move_focus((e->modifiers & MOD_SHIFT) != 0);
        return -1;
    }
    if (c != NULL && c->kind == CTL_FIELD) {
        if (accepts(c, e) && field_key(&c->field, e))
            field_changed(c);
        return -1;
    }
    if (c != NULL && e->key == KEY_SPACE) {
        if (c->kind == CTL_ACTION)
            activate(c);
        else
            choose(c);
        return -1;
    }
    if (c != NULL && (e->key == KEY_UP || e->key == KEY_DOWN || e->key == KEY_LEFT ||
                      e->key == KEY_RIGHT)) {
        move_focus(e->key == KEY_UP || e->key == KEY_LEFT);
        return -1;
    }
    /* A footer button has the keyboard. */
    if (e->key == KEY_LEFT || e->key == KEY_RIGHT) {
        int i = d.focus - MAX_CONTROLS;
        bool back = e->key == KEY_LEFT;
        i = (i + (back ? d.button_count - 1 : 1)) % d.button_count;
        d.focus = BUTTON_SLOT(i);
        damage_dialog();
        return -1;
    }
    if (e->key == KEY_SPACE)
        return d.focus - MAX_CONTROLS;
    /* In a message box, the first letter of a button presses it (S =
     * Save, D = Don't save, C = Cancel...). */
    uint32_t ch = e->codepoint | 0x20;
    if (d.kind == KIND_MESSAGE && ch >= 'a' && ch <= 'z' &&
        !(e->modifiers & (MOD_CTRL | MOD_ALT)))
        for (int i = 0; i < d.button_count; i++)
            if (((uint32_t)d.buttons[i][0] | 0x20) == ch)
                return i;
    return -1;
}

/* The slot (control or footer button) under (x, y), or -1. */
static int slot_at(int32_t x, int32_t y)
{
    for (int i = 0; i < d.button_count; i++)
        if (gfx_rect_contains(button_rect(i), x, y))
            return BUTTON_SLOT(i);
    for (int i = d.count - 1; i >= 0; i--) {
        const struct control *c = &d.controls[i];
        if (c->kind == CTL_LABEL || c->kind == CTL_HEADING || c->kind == CTL_PREVIEW)
            continue;
        if (gfx_rect_contains(control_rect(c), x, y))
            return i;
    }
    return -1;
}

int dialog_pointer(const struct input_event *e)
{
    if (d.kind == KIND_NONE)
        return -1;
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    int hit = slot_at(e->x, e->y);

    /* Dragging in the colour square or hue bar, or selecting in a field. */
    if (d.dragging >= 0) {
        if (e->buttons & BUTTON_LEFT)
            colors_drag(&d.controls[d.dragging], e->x, e->y);
        if (released)
            d.dragging = -1;
        return -1;
    }
    if (d.selecting) {
        struct control *c = &d.controls[d.focus];
        if (e->buttons & BUTTON_LEFT) {
            c->field.cursor = look_field_offset(control_rect(c), c->field.text,
                                                c->field.length, c->field.cursor, e->x);
            damage_dialog();
        }
        if (released)
            d.selecting = false;
        return -1;
    }

    if (hit != d.hover) {
        d.hover = hit;
        damage_dialog();
    }
    if (pressed) {
        d.pressed = hit;
        if (hit < 0 || hit >= MAX_CONTROLS) {
            if (hit >= 0)
                damage_dialog();
            return -1;
        }
        struct control *c = &d.controls[hit];
        switch (c->kind) {
        case CTL_FIELD:
            if (d.focus != hit || !(e->modifiers & MOD_SHIFT))
                c->field.anchor = look_field_offset(control_rect(c), c->field.text,
                                                    c->field.length, c->field.cursor, e->x);
            d.focus = hit;
            c->field.cursor = look_field_offset(control_rect(c), c->field.text,
                                                c->field.length, c->field.cursor, e->x);
            d.selecting = true;
            d.pressed = -1;
            break;
        case CTL_CHECK:
        case CTL_RADIO:
            d.focus = hit;
            choose(c);
            d.pressed = -1;
            break;
        case CTL_SV:
        case CTL_HUE:
            d.dragging = hit;
            d.pressed = -1;
            colors_drag(c, e->x, e->y);
            break;
        case CTL_SWATCH:
            if (c->id == ID_BASIC)
                colors_set_rgb(palette[c->index], ID_NONE);
            else if (c->index < app.custom_count)
                colors_set_rgb(app.custom[c->index], ID_NONE);
            d.pressed = -1;
            break;
        default:
            break;
        }
        damage_dialog();
        return -1;
    }
    if (released) {
        int was = d.pressed;
        d.pressed = -1;
        damage_dialog();
        if (was < 0 || was != hit)
            return -1;
        if (was >= MAX_CONTROLS)
            return was - MAX_CONTROLS;
        activate(&d.controls[was]);
    }
    return -1;
}
