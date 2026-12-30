/*
 * catalog.c - Kovalen UI's element catalogue (kui.h "the catalogue and
 * layout files"; TOOLKIT.md section 6c): every element a view can hold,
 * every property it can be given, and what each means.
 *
 * This is the one list the rest is made from. Layout files (layoutfile.c)
 * accept exactly the attributes it names, written as it says; the
 * documentation (docs/KUI_CATALOG.md) is generated from it; a designer's
 * property panel and the Lua and C# bindings (TK6, TK10) will read it.
 * The host tests check it against the code it describes: one entry per
 * kind, the same control traits as style.c, the same roles as meaning.c,
 * the same token names as tokens.h.
 *
 * The properties' order here is the order a saved layout file writes its
 * attributes in (internal.h's KUI__P_ numbers): only ever add at the end
 * of the element properties (before the part-only ones), so saved files
 * stay the same.
 */
#include "kui/internal.h"

#define B(p) KUI__BIT(KUI__P_##p)

/* ----------------------------------------------------------- the words -- */

#define ALIGNS "start center end"
#define MARKS  "none check dot chevron-down chevron-right cross ring arc chevron-up " \
               "search eye grip chevron-left calendar halo plus clock cut copy paste rename trash " \
               "open list archive path properties shortcut desktop star grid sort refresh undo " \
               "new apps gear terminal folder file transfers"
#define FONTS  "caption body strong subtitle title display mono"
#define STATES "hot pressed focused disabled checked warning danger over empty away " \
               "today outside marked weekend"

const uint8_t kui__status_tokens[4] = { KUI_C_ACCENT, KUI_C_GOOD, KUI_C_WARNING, KUI_C_DANGER };

const char *kui__word(const char *words, uint32_t index, size_t *length)
{
    if (words == NULL)
        return NULL;
    const char *p = words;
    for (;;) {
        while (*p == ' ')
            p++;
        if (*p == '\0')
            return NULL;
        const char *start = p;
        while (*p != '\0' && *p != ' ')
            p++;
        if (index == 0) {
            *length = (size_t)(p - start);
            return start;
        }
        index--;
    }
}

int32_t kui__word_index(const char *words, const char *word, size_t length)
{
    size_t n;
    const char *w;
    for (uint32_t i = 0; (w = kui__word(words, i, &n)) != NULL; i++)
        if (n == length && memcmp(w, word, n) == 0)
            return (int32_t)i;
    return -1;
}

const char *kui_catalog_states(void)
{
    return STATES;
}

/* ------------------------------------------------------ the properties -- */

#define INT_P(n, f, lo, hi, def, sum) \
    { n, KUI_CAT_INT, f, lo, hi, NULL, def, sum }
#define PROP(n, t, f, ch, def, sum) \
    { n, t, f, 0, 0, ch, def, sum }

static const struct kui_cat_prop props[KUI__P_TOTAL] = {
    [KUI__P_KEY] = PROP("key", KUI_CAT_NAME, KUI_CAT_IDENTITY, NULL, "",
        "names the element among its siblings: its state (the pointer, the focus, a "
        "scroll) follows the name, not the place"),
    [KUI__P_TEXT] = PROP("text", KUI_CAT_TEXT, KUI_CAT_BINDABLE, NULL, "",
        "the label, or a text's words; a file may write it as the element's content"),
    [KUI__P_TITLE] = PROP("title", KUI_CAT_TEXT, KUI_CAT_BINDABLE, NULL, "",
        "a group's caption, a dialog's or an empty page's title"),
    [KUI__P_HINT] = PROP("hint", KUI_CAT_TEXT, KUI_CAT_BINDABLE, NULL, "",
        "an empty page's line under its title"),
    [KUI__P_VARIANT] = PROP("variant", KUI_CAT_CHOICE, 0, NULL, "",
        "which built-in look a control has (the element's variants)"),
    [KUI__P_DISABLED] = PROP("disabled", KUI_CAT_BOOL, KUI_CAT_BINDABLE, NULL, "false",
        "shown dimmed; takes no input; refuses agents' actions"),
    [KUI__P_CHECKED] = PROP("checked", KUI_CAT_BOOL, KUI_CAT_BINDABLE, NULL, "false",
        "on, chosen or open (what it means is the element's)"),
    [KUI__P_OPEN] = PROP("open", KUI_CAT_BOOL, KUI_CAT_BINDABLE, NULL, "false",
        "an expander shows its content"),
    [KUI__P_VALUE] = INT_P("value", KUI_CAT_BINDABLE, INT32_MIN, INT32_MAX, "0",
        "a control's number: a slider's position, a list's chosen index, a date"),
    [KUI__P_MIN] = INT_P("min", KUI_CAT_BINDABLE, INT32_MIN, INT32_MAX, "0",
        "the smallest value"),
    [KUI__P_MAX] = INT_P("max", KUI_CAT_BINDABLE, INT32_MIN, INT32_MAX, "0",
        "the largest value"),
    [KUI__P_STEP] = INT_P("step", KUI_CAT_BINDABLE, INT32_MIN, INT32_MAX, "0",
        "how far a key moves the value (0: the element's own)"),
    [KUI__P_WARN_AT] = INT_P("warn-at", KUI_CAT_BINDABLE, INT32_MIN, INT32_MAX, "0",
        "a progress bar turns the warning colour from here (0: never)"),
    [KUI__P_DANGER_AT] = INT_P("danger-at", KUI_CAT_BINDABLE, INT32_MIN, INT32_MAX, "0",
        "... and the danger colour from here"),
    [KUI__P_MSG] = PROP("msg", KUI_CAT_NAME, 0, NULL, "",
        "the message it sends (the program maps the name to its number)"),
    [KUI__P_PLACEHOLDER] = PROP("placeholder", KUI_CAT_TEXT, KUI_CAT_BINDABLE, NULL, "",
        "shown grey while a text box is empty"),
    [KUI__P_MAX_LENGTH] = INT_P("max-length", 0, 0, KUI_TEXT_MAX, "0",
        "bytes a text box takes (0: 4096; a text area 65536)"),
    [KUI__P_DETAIL] = PROP("detail", KUI_CAT_TEXT, KUI_CAT_BINDABLE, NULL, "",
        "a menu item's shortcut, at its right"),
    [KUI__P_MARK] = PROP("mark", KUI_CAT_CHOICE, 0, MARKS, "none",
        "a drawn sign: a mark's, an icon button's, a navigation item's"),
    [KUI__P_STATUS] = PROP("status", KUI_CAT_CHOICE, 0, "accent good warning danger", "accent",
        "an info bar's colour"),
    [KUI__P_NAME] = PROP("name", KUI_CAT_TEXT, KUI_CAT_BINDABLE, NULL, "",
        "its name in the meaning tree when its text isn't one (an icon button)"),
    [KUI__P_CLASSES] = PROP("classes", KUI_CAT_TEXT, KUI_CAT_BINDABLE, NULL, "",
        "style classes, space-separated; later ones win"),
    [KUI__P_TEMPLATE] = PROP("template", KUI_CAT_NAME, 0, NULL, "",
        "a template the file defines: the control's look instead of the built-in one"),
    [KUI__P_WIDTH] = PROP("width", KUI_CAT_LENGTH, 0, NULL, "auto",
        "auto (as wide as the content), * or N* (a share of the room left), points, or "
        "a size token"),
    [KUI__P_HEIGHT] = PROP("height", KUI_CAT_LENGTH, 0, NULL, "auto", "the same, down"),
    [KUI__P_MIN_WIDTH] = INT_P("min-width", 0, 0, 65535, "0", "points"),
    [KUI__P_MAX_WIDTH] = INT_P("max-width", 0, 0, 65535, "0", "points; 0: no limit"),
    [KUI__P_MIN_HEIGHT] = INT_P("min-height", 0, 0, 65535, "0", "points"),
    [KUI__P_MAX_HEIGHT] = INT_P("max-height", 0, 0, 65535, "0", "points; 0: no limit"),
    [KUI__P_PAD] = PROP("pad", KUI_CAT_EDGES, 0, NULL, "0",
        "room inside its edges, points: all; left-right,top-bottom; or left,top,right,bottom"),
    [KUI__P_GAP] = INT_P("gap", 0, 0, 65535, "0", "points between its children"),
    [KUI__P_ALIGN_X] = PROP("align-x", KUI_CAT_CHOICE, 0, ALIGNS, "start",
        "where children sit across when there is room left"),
    [KUI__P_ALIGN_Y] = PROP("align-y", KUI_CAT_CHOICE, 0, ALIGNS, "start", "... and down"),
    [KUI__P_COLUMNS] = INT_P("columns", 0, 0, 255, "0", "a grid's columns (0 or 1: one)"),
    [KUI__P_BACKGROUND] = PROP("background", KUI_CAT_COLOR, 0, NULL, "none", "its face"),
    [KUI__P_BORDER] = PROP("border", KUI_CAT_COLOR, 0, NULL, "none", "a 1-pixel edge"),
    [KUI__P_COLOR] = PROP("color", KUI_CAT_COLOR, 0, NULL, "none",
        "text and marks (none: the theme's text colour)"),
    [KUI__P_RADIUS] = INT_P("radius", 0, 0, 65535, "0", "rounded corners, points"),
    [KUI__P_FONT] = PROP("font", KUI_CAT_CHOICE, 0, FONTS, "body", "a font token"),
    [KUI__P_TEXT_ALIGN] = PROP("text-align", KUI_CAT_CHOICE, 0, ALIGNS, "start",
        "where text sits in its room"),
    [KUI__P_WRAP] = PROP("wrap", KUI_CAT_BOOL, 0, NULL, "false",
        "text wraps to the width it is given"),
    [KUI__P_CLIP] = PROP("clip", KUI_CAT_BOOL, 0, NULL, "false",
        "children are cut at its edge"),
    [KUI__P_FOCUSABLE] = PROP("focusable", KUI_CAT_BOOL, 0, NULL, "false",
        "a custom element takes the keyboard"),
    [KUI__P_LEVEL] = INT_P("level", KUI_CAT_BINDABLE, 0, 255, "0",
        "a tree item's depth: 18-point indents"),
    [KUI__P_PLACEMENT] = PROP("placement", KUI_CAT_CHOICE, 0,
        "below above right over at center corner", "below",
        "where a pop-up goes: by its anchor, at a point, centred, in the corner"),
    [KUI__P_ANCHOR] = PROP("anchor", KUI_CAT_NAME, 0, NULL, "",
        "the key of an element earlier in the file that a pop-up is placed by"),
    [KUI__P_AT_X] = INT_P("at-x", KUI_CAT_BINDABLE, INT32_MIN, INT32_MAX, "0",
        "placement at: pixels in the window"),
    [KUI__P_AT_Y] = INT_P("at-y", KUI_CAT_BINDABLE, INT32_MIN, INT32_MAX, "0", "... down"),
    [KUI__P_COUNT] = INT_P("count", KUI_CAT_BINDABLE, 0, UINT32_MAX, "0", "a list's items"),
    [KUI__P_ITEM_HEIGHT] = INT_P("item-height", 0, 0, 65535, "0",
        "a list's rows, points (0: the row-height token; tiles 100)"),
    [KUI__P_ITEM_WIDTH] = INT_P("item-width", 0, 0, 65535, "0", "a tile list's tiles (0: 104)"),
    [KUI__P_TOOLTIP] = PROP("tooltip", KUI_CAT_TEXT, KUI_CAT_BINDABLE, NULL, "",
        "shown after the pointer rests on it half a second (and read by agents)"),
    [KUI__P_SHORTCUT] = PROP("shortcut", KUI_CAT_SHORTCUT, 0, NULL, "",
        "the window's keys that press it: Ctrl+S, F5, Delete"),
    [KUI__P_MULTI] = PROP("multi", KUI_CAT_BOOL, 0, NULL, "false",
        "a list where several items can be chosen (Ctrl, Shift, Ctrl+A)"),
    [KUI__P_FONT_SIZE] = INT_P("font-size", 0, 0, 200, "0",
        "points: the font's style at this size (0: the font token's size)"),
    [KUI__P_TRACK] = PROP("track", KUI_CAT_BOOL, 0, NULL, "false",
        "a custom element with a msg gets its pointer: hover, press (double-clicks), drag, "
        "release, wheel"),
    [KUI__P_SHARE] = INT_P("share", KUI_CAT_BINDABLE, 0, INT64_MAX, "0",
        "a share's size in its share bar, any unit (0 counts as 1)"),
    [KUI__P_PERSON_ONLY] = PROP("person-only", KUI_CAT_BOOL, 0, NULL, "false",
        "agents can't act on it, nor on anything inside it (the person's alone)"),
    [KUI__P_SOURCE] = PROP("source", KUI_CAT_CHOICE, KUI_CAT_PART, "none label detail", "none",
        "a text part shows the control's label or detail (or its own text=)"),
    [KUI__P_PART] = PROP("part", KUI_CAT_WORDS, KUI_CAT_PART, "ring up down reveal no-ring", "",
        "what the part is to its control: the focus ring goes round it; pressing it "
        "steps up or down; holding it reveals a password; the template shows focus itself"),
    [KUI__P_BIND] = PROP("bind", KUI_CAT_WORDS, KUI_CAT_PART,
        "background border color radius font visible", "",
        "the control's own style properties that land on this part"),
    [KUI__P_FILL] = PROP("fill", KUI_CAT_CHOICE, KUI_CAT_PART, "none value position", "none",
        "follows the control's value: as wide as its share, or placed along"),
    [KUI__P_SHOW] = PROP("show", KUI_CAT_WORDS, KUI_CAT_PART, "mark image", "",
        "shows the control's mark or image"),
    [KUI__P_CURSOR] = PROP("cursor", KUI_CAT_CHOICE, 0, "arrow text resize-lr resize-ud",
        "arrow", "the pointer's shape over it while it takes the pointer (a control, a "
        "list's item, a custom element with a msg); arrow: the toolkit's own"),
    [KUI__P_CONTENT_COLORS] = PROP("content-colors", KUI_CAT_BOOL, 0, NULL, "false",
        "its colours are its content (a colour sample, a chart's series): high contrast "
        "keeps them"),
    [KUI__P_WHEEL_PASSES] = PROP("wheel-passes", KUI_CAT_BOOL, 0, NULL, "false",
        "a tracked element leaves the wheel to the list or scroll box around it (its "
        "presses and drags stay its own); only with track"),
};

const struct kui_cat_prop *kui_catalog_props(uint32_t *count)
{
    if (count != NULL)
        *count = KUI__P_TOTAL;
    return props;
}

/* ----------------------------------------------- hints for a designer -- */

#define H(g, ed, f, d) { KUI_CAT_G_##g, KUI_CAT_ED_##ed, f, d }
#define ST KUI_CAT_H_STATE
#define DV KUI_CAT_H_DERIVED
#define DA KUI_CAT_H_DATA

static const struct kui_cat_hint hints[KUI__P_TOTAL] = {
    [KUI__P_KEY]         = H(IDENTITY, NAME, 0, NULL),
    [KUI__P_TEXT]        = H(CONTENT, TEXT, ST, NULL),     /* a text box's: the person's */
    [KUI__P_TITLE]       = H(CONTENT, TEXT, 0, NULL),
    [KUI__P_HINT]        = H(CONTENT, TEXT, 0, NULL),
    [KUI__P_VARIANT]     = H(CONTENT, CHOICE, 0, NULL),
    [KUI__P_DISABLED]    = H(BEHAVIOUR, TOGGLE, 0, NULL),
    [KUI__P_CHECKED]     = H(VALUE, TOGGLE, ST, NULL),
    [KUI__P_OPEN]        = H(VALUE, TOGGLE, ST, NULL),
    [KUI__P_VALUE]       = H(VALUE, NUMBER, ST, NULL),
    [KUI__P_MIN]         = H(VALUE, NUMBER, 0, NULL),
    [KUI__P_MAX]         = H(VALUE, NUMBER, 0, NULL),
    [KUI__P_STEP]        = H(VALUE, NUMBER, 0, NULL),
    [KUI__P_WARN_AT]     = H(VALUE, NUMBER, 0, NULL),
    [KUI__P_DANGER_AT]   = H(VALUE, NUMBER, 0, NULL),
    [KUI__P_MSG]         = H(BEHAVIOUR, MESSAGE, 0, NULL),
    [KUI__P_PLACEHOLDER] = H(CONTENT, TEXT, 0, NULL),
    [KUI__P_MAX_LENGTH]  = H(BEHAVIOUR, NUMBER, 0, NULL),
    [KUI__P_DETAIL]      = H(CONTENT, TEXT, 0, NULL),
    [KUI__P_MARK]        = H(CONTENT, CHOICE, 0, NULL),
    [KUI__P_STATUS]      = H(CONTENT, CHOICE, 0, NULL),
    [KUI__P_NAME]        = H(ACCESS, TEXT, DV, "its label or text"),
    [KUI__P_CLASSES]     = H(IDENTITY, CLASSES, 0, NULL),
    [KUI__P_TEMPLATE]    = H(IDENTITY, TEMPLATE, DV, "the built-in template of its kind and variant"),
    [KUI__P_WIDTH]       = H(LAYOUT, LENGTH, DV, "its content's width"),
    [KUI__P_HEIGHT]      = H(LAYOUT, LENGTH, DV, "its content's height"),
    [KUI__P_MIN_WIDTH]   = H(LAYOUT, NUMBER, 0, NULL),
    [KUI__P_MAX_WIDTH]   = H(LAYOUT, NUMBER, 0, NULL),
    [KUI__P_MIN_HEIGHT]  = H(LAYOUT, NUMBER, 0, NULL),
    [KUI__P_MAX_HEIGHT]  = H(LAYOUT, NUMBER, 0, NULL),
    [KUI__P_PAD]         = H(LAYOUT, EDGES, 0, NULL),
    [KUI__P_GAP]         = H(LAYOUT, NUMBER, 0, NULL),
    [KUI__P_ALIGN_X]     = H(LAYOUT, CHOICE, 0, NULL),
    [KUI__P_ALIGN_Y]     = H(LAYOUT, CHOICE, 0, NULL),
    [KUI__P_COLUMNS]     = H(LAYOUT, NUMBER, 0, NULL),
    [KUI__P_BACKGROUND]  = H(LOOK, COLOR, DV, "its template's, or its classes'"),
    [KUI__P_BORDER]      = H(LOOK, COLOR, DV, "its template's, or its classes'"),
    [KUI__P_COLOR]       = H(LOOK, COLOR, DV, "its template's, or its classes'"),
    [KUI__P_RADIUS]      = H(LOOK, NUMBER, DV, "its template's, or its classes'"),
    [KUI__P_FONT]        = H(LOOK, CHOICE, DV, "its template's, or its classes'"),
    [KUI__P_TEXT_ALIGN]  = H(LOOK, CHOICE, 0, NULL),
    [KUI__P_WRAP]        = H(LAYOUT, TOGGLE, 0, NULL),
    [KUI__P_CLIP]        = H(LAYOUT, TOGGLE, 0, NULL),
    [KUI__P_FOCUSABLE]   = H(BEHAVIOUR, TOGGLE, 0, NULL),
    [KUI__P_LEVEL]       = H(CONTENT, NUMBER, DA, NULL),
    [KUI__P_PLACEMENT]   = H(LAYOUT, CHOICE, 0, NULL),
    [KUI__P_ANCHOR]      = H(LAYOUT, ELEMENT, 0, NULL),
    [KUI__P_AT_X]        = H(LAYOUT, NUMBER, DA, NULL),
    [KUI__P_AT_Y]        = H(LAYOUT, NUMBER, DA, NULL),
    [KUI__P_COUNT]       = H(CONTENT, NUMBER, DA, NULL),
    [KUI__P_ITEM_HEIGHT] = H(LAYOUT, NUMBER, DV, "the body font's line and padding"),
    [KUI__P_ITEM_WIDTH]  = H(LAYOUT, NUMBER, 0, NULL),
    [KUI__P_TOOLTIP]     = H(ACCESS, TEXT, 0, NULL),
    [KUI__P_SHORTCUT]    = H(ACCESS, SHORTCUT, 0, NULL),
    [KUI__P_MULTI]       = H(BEHAVIOUR, TOGGLE, 0, NULL),
    [KUI__P_FONT_SIZE]   = H(LOOK, NUMBER, DV, "the font token's size"),
    [KUI__P_TRACK]       = H(BEHAVIOUR, TOGGLE, 0, NULL),
    [KUI__P_SHARE]       = H(CONTENT, NUMBER, DA, NULL),
    [KUI__P_PERSON_ONLY] = H(ACCESS, TOGGLE, 0, NULL),
    [KUI__P_SOURCE]      = H(PART, CHOICE, 0, NULL),
    [KUI__P_PART]        = H(PART, WORDS, 0, NULL),
    [KUI__P_BIND]        = H(PART, WORDS, 0, NULL),
    [KUI__P_FILL]        = H(PART, CHOICE, 0, NULL),
    [KUI__P_SHOW]        = H(PART, WORDS, 0, NULL),
    [KUI__P_CURSOR]      = H(LOOK, CHOICE, 0, NULL),
    [KUI__P_CONTENT_COLORS] = H(LOOK, TOGGLE, 0, NULL),
    [KUI__P_WHEEL_PASSES] = H(BEHAVIOUR, TOGGLE, 0, NULL),
};

const struct kui_cat_hint *kui_catalog_hints(uint32_t *count)
{
    if (count != NULL)
        *count = KUI__P_TOTAL;
    return hints;
}

/* ------------------------------------------------- what elements send -- */

/* Each element's messages (kui.h kui_cat_message), in kui_catalog's
 * order. The host tests drive the elements and check that what they send
 * is listed here, and that every element with a .message has some. */
#define M(el, w, when, v, t, l, xy) { el, KUI_WHAT_##w, when, v, t, l, xy }
#define WIN "where to put the menu, in the window"
static const struct kui_cat_message messages[] = {
    M("button", PRESS, "a click, Space or Enter, its shortcut, an agent's press", "its value", NULL, NULL, NULL),
    M("custom", PRESS, "focusable: a click, Space or Enter", NULL, NULL, NULL, "the pointer, in it"),
    M("custom", HOVER, "track: the pointer moved over it", NULL, NULL, NULL, "the pointer, in it"),
    M("custom", LEAVE, "track: the pointer left it", NULL, NULL, NULL, "the pointer, in it"),
    M("custom", DOWN, "track: the button went down on it", NULL, NULL, "1, or 2 for a double-click", "the pointer, in it"),
    M("custom", DRAG, "track: moved with the button held", NULL, NULL, NULL, "the pointer, in it (may be outside)"),
    M("custom", UP, "track: let go", "1 over it, 0 elsewhere or the window lost the keys", NULL, NULL, "the pointer, in it"),
    M("custom", WHEEL, "track: the wheel over it", "lines, + down", NULL, NULL, "the pointer, in it"),
    M("custom", MENU, "track: a right-click, the Menu key, Shift+F10", "0", NULL, NULL, WIN),
    M("checkbox", PRESS, "a click, Space", "what it is to become: 1 checked, 0 not", NULL, NULL, NULL),
    M("switch", PRESS, "a click, Space", "what it is to become: 1 on, 0 off", NULL, NULL, NULL),
    M("radio", PRESS, "a click, Space", "1", NULL, NULL, NULL),
    M("link", PRESS, "a click, Enter", "its value", NULL, NULL, NULL),
    M("slider", PRESS, "dragged, clicked on the track, or keys", "the new value, on a step", NULL, NULL, NULL),
    M("segment", PRESS, "a click, Space", "1", NULL, NULL, NULL),
    M("field", PRESS, "each edit; Enter", "KUI_EDIT_CHANGED, or KUI_EDIT_SUBMIT on Enter", "the text (text_len bytes)", NULL, NULL),
    M("password", PRESS, "each edit; Enter (never an agent)", "KUI_EDIT_CHANGED, or KUI_EDIT_SUBMIT on Enter", "the text (text_len bytes; wiped after the frame)", NULL, NULL),
    M("textarea", PRESS, "each edit", "KUI_EDIT_CHANGED", "the text (text_len bytes)", NULL, NULL),
    M("spinbox", PRESS, "Enter, leaving it, Up or Down, a chevron", "the new value", NULL, NULL, NULL),
    M("list", PRESS, "a click, the arrow keys", "the item chosen (and current)", NULL, NULL, NULL),
    M("list", ACTIVATE, "Enter on the item, a double-click", "the item", NULL, NULL, NULL),
    M("list", EXPAND, "a tree: Right on a closed item", "the item", NULL, NULL, NULL),
    M("list", COLLAPSE, "a tree: Left on an open item", "the item", NULL, NULL, NULL),
    M("list", TOGGLE, "multi: Ctrl+click, Space", "the item, in or out of the choice", NULL, NULL, NULL),
    M("list", RANGE, "multi: Shift+click, Shift+arrows", "where the range started", NULL, "where it ends", NULL),
    M("list", RANGE_ADD, "multi: Ctrl+Shift+click", "where the range started", NULL, "where it ends", NULL),
    M("list", ALL, "multi: Ctrl+A", "0", NULL, NULL, NULL),
    M("list", CURRENT, "multi: Ctrl+arrows", "the new current item (the choice stays)", NULL, NULL, NULL),
    M("list", MENU, "the Menu key, Shift+F10", "the chosen item, -1 none", NULL, NULL, WIN),
    M("item", PRESS, "a click (the list's message when it has none)", "its index", NULL, NULL, NULL),
    M("item", MENU, "a right-click (the list's message)", "its index", NULL, NULL, WIN),
    M("header", PRESS, "a click", "the direction asked for: 1 descending, 0 ascending", NULL, NULL, NULL),
    M("cell", PRESS, "a click", "its value", NULL, NULL, NULL),
    M("disclosure", PRESS, "a click, Space", "what it is to become: 1 open, 0 shut", NULL, NULL, NULL),
    M("layer", CLOSE, "Esc, a click outside it; a toast: a click on it", NULL, NULL, NULL, NULL),
    M("menu-item", PRESS, "a click, Enter, its shortcut", "its value", NULL, NULL, NULL),
    M("menu-title", PRESS, "a click, Alt and its letter", "1 open it, 0 close it", NULL, NULL, NULL),
    M("dropdown", PRESS, "a click, Space", "1 open its list, 0 close it", NULL, NULL, NULL),
    M("tab", PRESS, "a click, the arrow keys", "1", NULL, NULL, NULL),
    M("nav", PRESS, "a click", "1", NULL, NULL, NULL),
    M("splitter", PRESS, "dragged, or the arrow keys", "the pane before it, in points", NULL, NULL, NULL),
    M("crumb", PRESS, "a click", "its value (which step)", NULL, NULL, NULL),
    M("calendar", PRESS, "the arrow keys, Page Up/Down", "the date (kui_date)", NULL, NULL, NULL),
    M("day", PRESS, "a click (the calendar's message when it has none)", "its date (kui_date)", NULL, NULL, NULL),
    M("swatch", PRESS, "a click", "its value", NULL, NULL, NULL),
    M("command", PRESS, "its shortcut, an agent's press", "its value", NULL, NULL, NULL),
    M("sharebar", PRESS, "a click on a share, the arrow keys", "the share's place", NULL, NULL, NULL),
    M("sharebar", MENU, "the Menu key, Shift+F10", "the chosen share's place, -1 none", NULL, NULL, WIN),
    M("share", MENU, "a right-click (its bar's message)", "its place", NULL, NULL, WIN),
    M("expander", PRESS, "a click on its title, Space", "what it is to become: 1 open, 0 shut", NULL, NULL, NULL),
    M("dialog", CLOSE, "Esc", NULL, NULL, NULL, NULL),
    M("menu", CLOSE, "Esc, a click outside it", NULL, NULL, NULL, NULL),
    M("infobar", PRESS, "its close button (close_msg)", "0", NULL, NULL, NULL),
    M("time-picker", PRESS, "Enter, leaving it, Up or Down, a chevron", "the new time, minutes after midnight", NULL, NULL, NULL),
};

const struct kui_cat_message *kui_catalog_messages(const char *element, uint32_t *count)
{
    uint32_t total = sizeof messages / sizeof messages[0];
    if (element == NULL) {
        if (count != NULL)
            *count = total;
        return messages;
    }
    uint32_t first = total, n = 0;
    for (uint32_t i = 0; i < total; i++)
        if (strcmp(messages[i].element, element) == 0) {
            if (first == total)
                first = i;
            n++;
        }
    if (count != NULL)
        *count = n;
    return n > 0 ? &messages[first] : NULL;
}

/* -------------------------------------------------------- the elements -- */

#define SIZE   (B(WIDTH) | B(HEIGHT) | B(MIN_WIDTH) | B(MAX_WIDTH) | B(MIN_HEIGHT) | B(MAX_HEIGHT))
#define ID     (B(KEY) | B(NAME) | B(DISABLED) | B(TOOLTIP) | B(PERSON_ONLY) | B(CURSOR))
#define STYLED (B(CLASSES))
#define BOXL   (B(PAD) | B(GAP) | B(ALIGN_X) | B(ALIGN_Y) | B(BACKGROUND) | B(BORDER) | \
                B(RADIUS) | B(CLIP))
#define TXTL   (B(COLOR) | B(FONT) | B(TEXT_ALIGN) | B(WRAP) | B(FONT_SIZE))
#define CLOOK  (B(BACKGROUND) | B(BORDER) | B(COLOR) | B(RADIUS) | B(FONT) | B(FONT_SIZE))
#define CTRL   (ID | SIZE | STYLED | B(MSG) | B(TEMPLATE) | CLOOK | B(SHORTCUT))
#define RANGE  (B(VALUE) | B(MIN) | B(MAX) | B(STEP))
#define PART_ATTRS (B(SOURCE) | B(PART) | B(BIND) | B(FILL) | B(SHOW))

#define ST_PRESS  (KUI_ST_HOT | KUI_ST_PRESSED | KUI_ST_FOCUSED | KUI_ST_DISABLED | KUI_ST_AWAY)
#define ST_CHECK  (ST_PRESS | KUI_ST_CHECKED)
#define ST_TEXT   (KUI_ST_HOT | KUI_ST_FOCUSED | KUI_ST_DISABLED | KUI_ST_EMPTY | KUI_ST_AWAY | \
                   KUI_ST_OVER)

#define CTL    KUI_CAT_CONTROL
#define INP    KUI_CAT_INPUT
#define CHK    KUI_CAT_CHECKABLE
#define FILE_  KUI_CAT_IN_FILES
#define PART   KUI_CAT_IS_PART

#define E(n, k, c, f, role, var, msg, props, st, sum) \
    { n, k, c, f, role, var, msg, sum, props, st }

static const struct kui_cat_element elements[] = {
    /* the kinds (enum kui_kind), in their order */
    E("row", KUI_ROW, KUI_CAT_CHILDREN, FILE_ | PART, "group", NULL, NULL,
      ID | SIZE | STYLED | BOXL, 0, "children side by side, left to right"),
    E("column", KUI_COLUMN, KUI_CAT_CHILDREN, FILE_ | PART, "group", NULL, NULL,
      ID | SIZE | STYLED | BOXL, 0, "children one under another"),
    E("stack", KUI_STACK, KUI_CAT_CHILDREN, FILE_ | PART, "group", NULL, NULL,
      ID | SIZE | STYLED | BOXL, 0, "children on top of each other, later ones on top"),
    E("grid", KUI_GRID, KUI_CAT_CHILDREN, FILE_ | PART, "group", NULL, NULL,
      ID | SIZE | STYLED | BOXL | B(COLUMNS), 0, "children in equal columns, row by row"),
    E("scroll", KUI_SCROLL, KUI_CAT_CHILDREN, FILE_, "scroll", NULL, NULL,
      ID | SIZE | STYLED | BOXL, 0, "a column in a viewport that scrolls up and down"),
    E("text", KUI_TEXT, KUI_CAT_LABEL, FILE_ | PART, "text", NULL, NULL,
      ID | SIZE | STYLED | TXTL | B(TEXT) | B(BACKGROUND) | B(PAD), KUI_ST_DISABLED,
      "a line of text, or with wrap a paragraph"),
    E("button", KUI_BUTTON, KUI_CAT_LABEL, CTL | INP | FILE_, "button",
      "normal primary danger flat icon tool", "pressed: its value",
      CTRL | B(TEXT) | B(VARIANT) | B(MARK) | B(VALUE), ST_PRESS,
      "a push button; an icon button shows its mark"),
    E("custom", KUI_CUSTOM, KUI_CAT_EMPTY, 0, "custom", NULL, "pressed (when focusable)",
      ID | SIZE | STYLED | B(BACKGROUND) | B(BORDER) | B(RADIUS) | B(FOCUSABLE) | B(MSG) | B(TRACK),
      KUI_ST_HOT | KUI_ST_PRESSED | KUI_ST_FOCUSED,
      "drawn by the program (a painter): put a slot in a file"),
    E("box", KUI_BOX, KUI_CAT_EMPTY, FILE_ | PART, "decoration", NULL, NULL,
      ID | SIZE | STYLED | B(BACKGROUND) | B(BORDER) | B(RADIUS) | B(PAD), 0,
      "a decorated box with no children (a knob, a swatch's face)"),
    E("mark", KUI_MARK, KUI_CAT_EMPTY, FILE_ | PART, "decoration", NULL, NULL,
      ID | SIZE | STYLED | B(MARK) | B(COLOR) | B(VALUE) | B(PAD), 0,
      "a small drawn sign, scaled to its room"),
    E("checkbox", KUI_CHECKBOX, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "checkbox", NULL,
      "pressed: !checked", CTRL | B(TEXT) | B(CHECKED), ST_CHECK, "a check box and its label"),
    E("switch", KUI_SWITCH, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "switch", NULL,
      "pressed: !checked", CTRL | B(TEXT) | B(CHECKED), ST_CHECK, "an on/off switch"),
    E("radio", KUI_RADIO, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "radio", NULL,
      "pressed: 1", CTRL | B(TEXT) | B(CHECKED), ST_CHECK, "one choice of several"),
    E("image", KUI_IMAGE, KUI_CAT_EMPTY, PART, "image", NULL, NULL,
      ID | SIZE | STYLED | B(RADIUS), 0,
      "a picture, scaled to fit (the program's pixels: put a slot in a file)"),
    E("link", KUI_LINK, KUI_CAT_LABEL, CTL | INP | FILE_, "link", NULL, "pressed: its value",
      CTRL | B(TEXT) | B(VALUE), ST_PRESS, "text that acts"),
    E("badge", KUI_BADGE, KUI_CAT_LABEL, CTL | FILE_, "badge",
      "count info warning error question", NULL,
      ID | SIZE | STYLED | B(TEMPLATE) | CLOOK | B(TEXT) | B(VARIANT), 0,
      "a count in a pill, or a status sign"),
    E("progress", KUI_PROGRESS, KUI_CAT_EMPTY, CTL | FILE_, "progress", NULL, NULL,
      ID | SIZE | STYLED | B(TEMPLATE) | CLOOK | B(VALUE) | B(MIN) | B(MAX) | B(WARN_AT) |
      B(DANGER_AT), KUI_ST_WARNING | KUI_ST_DANGER, "a bar filled by its value"),
    E("slider", KUI_SLIDER, KUI_CAT_EMPTY, CTL | INP | FILE_, "slider", NULL,
      "while dragged and for keys: the new value", CTRL | RANGE, ST_PRESS,
      "a value chosen along a track"),
    E("segment", KUI_SEGMENT, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "segment", NULL,
      "pressed: 1", CTRL | B(TEXT) | B(CHECKED), ST_CHECK,
      "one part of a segmented control"),
    E("spinner", KUI_SPINNER, KUI_CAT_EMPTY, CTL | FILE_, "busy", NULL, NULL,
      ID | SIZE | STYLED | B(TEMPLATE) | CLOOK | B(VALUE), 0, "busy: a turning arc"),
    E("field", KUI_FIELD, KUI_CAT_LABEL, CTL | INP | FILE_, "textbox", "plain search bare",
      "each edit: the new text", CTRL | B(TEXT) | B(VARIANT) | B(PLACEHOLDER) | B(MAX_LENGTH),
      ST_TEXT, "a one-line text box (search: a magnifier, Esc clears; bare: no face or edge)"),
    E("password", KUI_PASSWORD, KUI_CAT_LABEL, CTL | INP | FILE_, "password", NULL,
      "each edit: the new text", ID | SIZE | B(MSG) | B(TEXT) | B(PLACEHOLDER) | B(MAX_LENGTH),
      ST_TEXT, "the system's password box: never restyled, never read by agents"),
    E("textarea", KUI_TEXTAREA, KUI_CAT_LABEL, CTL | INP | FILE_, "textarea", NULL,
      "each edit: the new text", CTRL | B(TEXT) | B(PLACEHOLDER) | B(MAX_LENGTH), ST_TEXT,
      "several lines of text"),
    E("spinbox", KUI_SPINBOX, KUI_CAT_EMPTY, CTL | INP | FILE_, "spinbox", "number time",
      "on Enter, leaving it, a key or a chevron: the new value", CTRL | RANGE | B(VARIANT),
      ST_TEXT, "a number (or a time) typed or stepped"),
    E("editor", KUI_EDITOR, KUI_CAT_EMPTY, PART, "group", NULL, NULL, SIZE | CLOOK | B(PAD), 0,
      "a template part: draws its control's text, selection and caret"),
    E("list", KUI_LIST, KUI_CAT_CHILDREN, 0, "list", "rows grid tiles",
      "keys and clicks: the chosen index",
      ID | SIZE | STYLED | BOXL | B(MSG) | B(VALUE) | B(COUNT) | B(ITEM_HEIGHT) |
      B(ITEM_WIDTH) | B(VARIANT) | B(MULTI), KUI_ST_FOCUSED,
      "rows the program describes as they come into sight: put a slot in a file"),
    E("item", KUI_ITEM, KUI_CAT_CHILDREN, INP | CHK, "item", NULL, "activated: its index",
      ID | SIZE | STYLED | BOXL | B(VALUE) | B(CHECKED) | B(LEVEL),
      KUI_ST_HOT | KUI_ST_CHECKED | KUI_ST_AWAY, "a list's row or tile"),
    E("header", KUI_HEADER, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "columnheader",
      "ascending descending", "pressed: the direction asked for", CTRL | B(TEXT) | B(CHECKED) | B(VARIANT) |
      B(VALUE), ST_CHECK, "a column header that sorts (checked: sorted by it)"),
    E("cell", KUI_CELL, KUI_CAT_CHILDREN, INP | CHK, "cell", NULL, "pressed (with a msg): its value",
      ID | SIZE | STYLED | BOXL | B(CHECKED) | B(MSG) | B(VALUE), KUI_ST_CHECKED,
      "a data grid's cell"),
    E("disclosure", KUI_DISCLOSURE, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "disclosure",
      "plain header", "pressed: !checked", CTRL | B(TEXT) | B(CHECKED) | B(VARIANT), ST_CHECK,
      "a fold chevron (header: with its label, an expander's)"),
    E("layer", KUI_LAYER, KUI_CAT_CHILDREN, FILE_, "menu",
      "menu list tooltip dialog flyout toast", "a click outside or Esc: close",
      ID | SIZE | STYLED | BOXL | B(VARIANT) | B(PLACEMENT) | B(ANCHOR) | B(AT_X) | B(AT_Y) |
      B(MSG), 0, "a pop-up above everything: a menu, a list, a tooltip, a dialog"),
    E("menu-item", KUI_MENU_ITEM, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "menuitem",
      "plain submenu choice", "pressed: its value", CTRL | B(TEXT) | B(DETAIL) | B(CHECKED) |
      B(VARIANT) | B(MARK) | B(VALUE), ST_CHECK, "a menu's row"),
    E("menu-title", KUI_MENU_TITLE, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "menutitle", NULL,
      "pressed: 1 open, 0 close", CTRL | B(TEXT) | B(CHECKED) | B(VALUE), ST_CHECK,
      "a menu bar's title (checked: its menu is open)"),
    E("dropdown", KUI_DROPDOWN, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "dropdown", NULL,
      "pressed: the program opens its list", CTRL | B(TEXT) | B(CHECKED), ST_CHECK,
      "a closed drop-down: its text is the value"),
    E("tab", KUI_TAB, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "tab", "plain page",
      "pressed: 1", CTRL | B(TEXT) | B(CHECKED) | B(VARIANT) | B(VALUE), ST_CHECK,
      "a tab (page: joins the page under it)"),
    E("nav", KUI_NAV, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "navitem", NULL,
      "pressed: 1", CTRL | B(TEXT) | B(CHECKED) | B(MARK) | B(VALUE), ST_CHECK,
      "a sidebar's item (checked: you are here)"),
    E("splitter", KUI_SPLITTER, KUI_CAT_EMPTY, CTL | INP | FILE_, "separator", "columns rows",
      "dragged or keyed: the new size", CTRL | RANGE | B(VARIANT), ST_PRESS,
      "between two panes: its value is the size of the one before it, points"),
    E("crumb", KUI_CRUMB, KUI_CAT_LABEL, CTL | INP | CHK | FILE_, "crumb", "plain edit",
      "pressed: its value", CTRL | B(TEXT) | B(CHECKED) | B(VARIANT) | B(VALUE), ST_CHECK,
      "a breadcrumb's step"),
    E("calendar", KUI_CALENDAR, KUI_CAT_CHILDREN, 0, "calendar", NULL, "keys: the date",
      ID | B(MSG) | B(VALUE) | B(MIN), KUI_ST_FOCUSED,
      "a month of days (code: kui_calendar; put a slot in a file)"),
    E("day", KUI_DAY, KUI_CAT_EMPTY, CTL | INP | CHK, "day", NULL, "pressed: its date",
      CTRL | B(VALUE) | B(CHECKED), ST_CHECK | KUI_ST_TODAY | KUI_ST_OUTSIDE | KUI_ST_MARKED |
      KUI_ST_WEEKEND, "a calendar's day"),
    E("swatch", KUI_SWATCH, KUI_CAT_EMPTY, CTL | INP | CHK | FILE_, "swatch", NULL,
      "pressed: its value", CTRL | B(VALUE) | B(CHECKED), ST_CHECK, "a colour to choose"),
    E("command", KUI_COMMAND, KUI_CAT_EMPTY, FILE_, "command", NULL,
      "its shortcut, or an agent: its value", B(KEY) | B(NAME) | B(DISABLED) | B(SHORTCUT) |
      B(MSG) | B(VALUE), 0,
      "a command of the window: no look; its shortcut works whatever is open"),
    E("sharebar", KUI_SHAREBAR, KUI_CAT_CHILDREN, FILE_, "sharebar", NULL,
      "keys and clicks: the chosen share's place",
      ID | SIZE | STYLED | B(GAP) | B(MSG) | B(VALUE) | B(ITEM_WIDTH) | B(PLACEHOLDER) |
      B(FONT), KUI_ST_FOCUSED,
      "shares side by side, each as wide as its share (at least item-width points, 0: 46): "
      "Disks' partition map"),
    E("share", KUI_SHARE, KUI_CAT_CHILDREN, INP | CHK | FILE_, "share", "used free",
      "its bar's message: a right-click asks for a menu",
      ID | SIZE | STYLED | B(PAD) | B(ALIGN_X) | B(ALIGN_Y) | B(SHARE) | B(CHECKED) |
      B(VARIANT) | B(COLOR) | B(VALUE) | B(MAX),
      KUI_ST_HOT | KUI_ST_CHECKED,
      "one share of a share bar: its colour, how full (value of max), chosen; free: hatched"),
    /* built from the kinds (kui.h's conveniences) */
    E("slot", 0, KUI_CAT_EMPTY, FILE_, "group", NULL, NULL,
      B(KEY) | SIZE | BOXL, 0,
      "a column the program fills with code (the binding's slot, by its key)"),
    E("card", 0, KUI_CAT_CHILDREN, FILE_, "group", NULL, NULL,
      ID | SIZE | STYLED | B(GAP) | B(ALIGN_X) | B(ALIGN_Y), 0,
      "a column on the card colour, 8-point corners, 12 points in"),
    E("group", 0, KUI_CAT_CHILDREN, FILE_, "group", NULL, NULL, ID | SIZE | B(TITLE), 0,
      "a caption over a card"),
    E("expander", 0, KUI_CAT_CHILDREN, FILE_, "group", NULL, "pressed: the open state asked for",
      ID | SIZE | B(TEXT) | B(OPEN) | B(MSG), 0,
      "a header that shows or hides its content (the program keeps open)"),
    E("dialog", 0, KUI_CAT_CHILDREN, FILE_, "dialog", NULL, "Esc: close",
      ID | SIZE | B(TITLE) | B(MSG) | B(GAP), 0,
      "a modal pop-up in the window's middle: content, then a row of buttons"),
    E("menu", 0, KUI_CAT_CHILDREN, FILE_, "menu", NULL, "a click outside or Esc: close",
      ID | SIZE | B(PLACEMENT) | B(ANCHOR) | B(AT_X) | B(AT_Y) | B(MSG), 0,
      "a menu's pop-up (menu-items)"),
    E("menu-separator", 0, KUI_CAT_EMPTY, FILE_, "decoration", NULL, NULL, B(KEY), 0,
      "a menu's line between groups of items"),
    E("separator", 0, KUI_CAT_EMPTY, FILE_, "decoration", NULL, NULL, B(KEY), 0,
      "a 1-point line across"),
    E("separator-v", 0, KUI_CAT_EMPTY, FILE_, "decoration", NULL, NULL, B(KEY), 0,
      "a 1-point line down"),
    E("menubar", 0, KUI_CAT_CHILDREN, FILE_, "group", NULL, NULL, B(KEY) | B(GAP), 0,
      "a menu bar (menu-titles)"),
    E("toolbar", 0, KUI_CAT_CHILDREN, FILE_, "group", NULL, NULL, B(KEY) | B(GAP), 0,
      "a tool bar's band (toolbar-line after it)"),
    E("toolbar-line", 0, KUI_CAT_EMPTY, FILE_, "decoration", NULL, NULL, B(KEY), 0,
      "the dark line under a tool bar"),
    E("statusbar", 0, KUI_CAT_CHILDREN, FILE_, "group", NULL, NULL, B(KEY) | B(GAP), 0,
      "a status bar, a line above it"),
    E("tab-page", 0, KUI_CAT_CHILDREN, FILE_, "group", NULL, NULL,
      ID | SIZE | B(PAD) | B(GAP), 0, "the card page tabs join"),
    E("segmented", 0, KUI_CAT_CHILDREN, FILE_, "group", NULL, NULL, ID | SIZE | B(GAP), 0,
      "a segmented control's track (segments)"),
    E("empty", 0, KUI_CAT_EMPTY, FILE_, "group", NULL, NULL,
      ID | SIZE | B(TITLE) | B(HINT) | B(MARK), 0,
      "an empty page: a big grey sign, its title and a hint"),
    E("infobar", 0, KUI_CAT_LABEL, FILE_, "status", NULL, "its close button",
      B(KEY) | B(TEXT) | B(STATUS) | B(MSG), 0,
      "a band of a status colour with a message and a close button"),
    E("time-picker", 0, KUI_CAT_EMPTY, FILE_, "spinbox", NULL, "the new time (minutes)",
      CTRL | RANGE, ST_TEXT, "a time typed or stepped as 24-hour 14:30"),
};

#define ELEMENT_COUNT (sizeof elements / sizeof elements[0])

const struct kui_cat_element *kui_catalog(uint32_t *count)
{
    if (count != NULL)
        *count = (uint32_t)ELEMENT_COUNT;
    return elements;
}

/* The properties past 1.0's mask follow from the element's others:
 * content-colors goes with any colour property (background, border or
 * color), on every element that has one; wheel-passes (K683) with track,
 * since it changes only what a tracked element does with the wheel. */
struct kui__props kui__element_props(const struct kui_cat_element *e)
{
    struct kui__props s = { .lo = e->props, .hi = 0 };
    if (e->props & (B(BACKGROUND) | B(BORDER) | B(COLOR)))
        kui__props_add(&s, KUI__P_CONTENT_COLORS);
    if (e->props & B(TRACK))
        kui__props_add(&s, KUI__P_WHEEL_PASSES);
    return s;
}

bool kui_catalog_has(const struct kui_cat_element *e, uint32_t prop)
{
    if (e == NULL || prop >= KUI__P_TOTAL)
        return false;
    return kui__props_has(kui__element_props(e), prop);
}

const struct kui_cat_element *kui_catalog_find(const char *name)
{
    if (name == NULL)
        return NULL;
    for (size_t i = 0; i < ELEMENT_COUNT; i++)
        if (strcmp(elements[i].name, name) == 0)
            return &elements[i];
    return NULL;
}
