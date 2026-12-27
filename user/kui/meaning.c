/*
 * meaning.c - the meaning tree of a frame as text (kui_meaning; docs/
 * TOOLKIT.md section 6, "The meaning tree"). It is what a screen reader,
 * an automated test or an AI agent reads to know what is on the window and
 * what can be done there, without looking at pixels (docs/AI.md 3.1:
 * honest machine-readable state).
 *
 *   kui-meaning 1 elements=6 width=400 height=300 scale=100 agents=on
 *   group id=8f3a... at=0,0,400,300
 *     text id=1c02... name="Clicks: 3" at=16,16,80,16
 *     button id=77d1... name="Add one" state=focused actions=press,focus at=16,40,90,30
 *
 * One line per element, indented two spaces per level. Fields, in this
 * order, each left out when empty: the role; id= (16 hex digits); name=
 * (quoted: \" \\, bytes below 0x20 or 0x7F and bytes that aren't UTF-8
 * as \xNN, and the characters gfx_text_safe would hide - C1 controls,
 * bidirectional controls, zero-width and invisible ones - as \uXXXX, so
 * a reader sees that they are there and can't be fooled by them (K778);
 * at most 200 bytes of the text, then "..." after the quote); state= (disabled, focused, hot,
 * pressed, checked, comma-separated); actions= (press, focus);
 * scroll=Y/MAX (pixels; a scroll box); at=X,Y,W,H (pixels).
 * Roles: group (row, column, stack, grid), scroll, text, button,
 * checkbox, switch, radio, custom, decoration (a box or mark), image,
 * link, badge, progress, slider, segment, busy. After at=,
 * value=V/MIN-MAX for a progress bar or slider (the action "set" takes
 * a value: kui_act_value). A spin box says value=V/MIN-MAX too and
 * actions=set,step (K566: "set" by kui_act_value, clamped as typed text
 * is; "step" its arrows and keys, as before). A control's template parts are its look,
 * not its meaning: they are not listed. Version 1 only ever gains roles,
 * and fields at the end of a line; a reader skips what it doesn't know.
 * TK3c added, last on a line: tip= (the tooltip, quoted) and shortcut=
 * (the keys that press it, "Ctrl+S"); the role command; the state
 * multiple (a list where several can be chosen). 1.5 added, last on the
 * first line: contrast=high while the person has high contrast on (the
 * window is then drawn in High contrast black's colours, kui_set_theme);
 * left out otherwise, also when an app draws a high-contrast theme of its
 * own - that is its look, not the person's setting. 24 December 2026
 * added, last on a list's line: scroll=Y/MAX, as a scroll box's.
 */
#include "kui/internal.h"
#include "gfx/font.h"

#define NAME_MAX_SHOWN 200

struct out {
    char  *buffer;
    size_t size, length;
};

static void add(struct out *o, const char *text, size_t length)
{
    if (o->length < o->size) {
        size_t room = o->size - o->length;
        memcpy(o->buffer + o->length, text, length < room ? length : room);
    }
    o->length += length;
}

static void adds(struct out *o, const char *text)
{
    add(o, text, strlen(text));
}

static void addf(struct out *o, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void addf(struct out *o, const char *format, ...)
{
    char line[160];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    adds(o, line);
}

static void quoted(struct out *o, const char *text, size_t length)
{
    static const char hex[] = "0123456789abcdef";
    bool cut = length > NAME_MAX_SHOWN;
    if (cut) {
        length = NAME_MAX_SHOWN;
        /* don't cut a UTF-8 character in two */
        while (length > 0 && ((uint8_t)text[length] & 0xC0) == 0x80)
            length--;
    }
    add(o, "\"", 1);
    const char *p = text, *end = text + length;
    while (p < end) {
        const char *was = p;
        uint32_t c = gfx_utf8_next(&p, end);
        /* gfx_utf8_next gives U+FFFD and steps one byte for a byte that
         * isn't UTF-8 (or a character cut off); a U+FFFD written as such
         * is its three bytes. */
        bool bad = c == 0xFFFD && !(p - was == 3 && (uint8_t)was[0] == 0xEF);
        if (bad || c < 0x20 || c == 0x7F) {
            uint8_t b = (uint8_t)*was;
            char e[4] = { '\\', 'x', hex[b >> 4], hex[b & 15] };
            add(o, e, 4);
            p = was + 1;
        } else if (c == '"' || c == '\\') {
            char e[2] = { '\\', (char)c };
            add(o, e, 2);
        } else if (gfx_text_hides(c)) {        /* all below U+10000 */
            char e[6] = { '\\', 'u', hex[c >> 12 & 15], hex[c >> 8 & 15], hex[c >> 4 & 15],
                          hex[c & 15] };
            add(o, e, 6);
        } else {
            add(o, was, (size_t)(p - was));
        }
    }
    add(o, "\"", 1);
    if (cut)
        add(o, "...", 3);
}

/* The node after i in a walk of the tree (parent, children, siblings). */
static int32_t next_in_tree(const kui_ui *ui, int32_t i)
{
    if (ui->nodes[i].first != KUI_NONE)
        return ui->nodes[i].first;
    for (; i != KUI_NONE; i = ui->nodes[i].parent)
        if (ui->nodes[i].next != KUI_NONE)
            return ui->nodes[i].next;
    return KUI_NONE;
}

/* A layer's role by what it is. */
static const char *layer_role(uint8_t variant)
{
    switch (variant) {
    case KUI_LAYER_LIST:    return "listbox";
    case KUI_LAYER_TOOLTIP: return "tooltip";
    case KUI_LAYER_DIALOG:  return "dialog";
    case KUI_LAYER_TOAST:   return "status";
    case KUI_LAYER_FLYOUT:  return "popup";
    default:                return "menu";
    }
}

static const char *role(uint8_t kind)
{
    switch (kind) {
    case KUI_SCROLL: return "scroll";
    case KUI_TEXT:   return "text";
    case KUI_BUTTON: return "button";
    case KUI_CUSTOM: return "custom";
    case KUI_CHECKBOX: return "checkbox";
    case KUI_SWITCH: return "switch";
    case KUI_RADIO:  return "radio";
    case KUI_BOX:
    case KUI_MARK:   return "decoration";
    case KUI_IMAGE:  return "image";
    case KUI_LINK:   return "link";
    case KUI_BADGE:  return "badge";
    case KUI_PROGRESS: return "progress";
    case KUI_SLIDER: return "slider";
    case KUI_SEGMENT: return "segment";
    case KUI_SPINNER: return "busy";
    case KUI_FIELD:  return "textbox";
    case KUI_TEXTAREA: return "textarea";
    case KUI_PASSWORD: return "password";
    case KUI_SPINBOX: return "spinbox";
    case KUI_LIST:   return "list";
    case KUI_ITEM:   return "item";
    case KUI_HEADER: return "columnheader";
    case KUI_CELL:   return "cell";
    case KUI_DISCLOSURE: return "disclosure";
    case KUI_MENU_ITEM: return "menuitem";
    case KUI_MENU_TITLE: return "menutitle";
    case KUI_DROPDOWN: return "dropdown";
    case KUI_TAB:    return "tab";
    case KUI_NAV:    return "navitem";
    case KUI_SPLITTER: return "separator";
    case KUI_CRUMB:  return "crumb";
    case KUI_CALENDAR: return "calendar";
    case KUI_DAY:    return "day";
    case KUI_SWATCH: return "swatch";
    case KUI_COMMAND: return "command";
    case KUI_SHAREBAR: return "sharebar";
    case KUI_SHARE:  return "share";
    default:         return "group";
    }
}

const char *kui__role(uint8_t kind, uint8_t variant)
{
    return kind == KUI_LAYER ? layer_role(variant) : role(kind);
}

/* A list item: "," before all but the first. */
static void item(struct out *o, bool *first, const char *field, const char *word)
{
    adds(o, *first ? field : ",");
    adds(o, word);
    *first = false;
}

size_t kui_meaning(const kui_ui *ui, char *buffer, size_t size)
{
    struct out o = { buffer, size > 0 ? size - 1 : 0, 0 };
    uint32_t total = ui->ended ? ui->node_count : 0, count = 0;
    for (uint32_t i = 0; i < total; i++)
        count += ui->nodes[i].part == NULL;
    static const char *const agents[] = { "on", "paused", "off" };
    addf(&o, "kui-meaning 1 elements=%u width=%d height=%d scale=%u agents=%s%s\n",
         (unsigned)count, (int)ui->width, (int)ui->height, (unsigned)ui->scale,
         ui->as_root ? "off" : agents[ui->agents],     /* K539: a root program's */
         ui->choices.high_contrast ? " contrast=high" : "");
    /* the tree's order (a pop-up is listed under the window, after what
     * came before it), not the array's */
    for (int32_t i = total > 0 ? 0 : KUI_NONE; i != KUI_NONE; i = next_in_tree(ui, i)) {
        const struct kui_node *n = &ui->nodes[i];
        if (n->part != NULL)
            continue;
        for (uint32_t d = 0; d < n->depth; d++)
            adds(&o, "  ");
        addf(&o, "%s id=%016llx", n->kind == KUI_LAYER ? layer_role(n->p.variant) : role(n->kind),
             (unsigned long long)n->id);
        size_t name_length;
        const char *name = kui__name(ui, n, &name_length);
        if (name_length > 0) {
            adds(&o, " name=");
            quoted(&o, name, name_length);
        }
        bool first = true;
        if (n->p.flags & KUI_DISABLED)
            item(&o, &first, " state=", "disabled");
        if (n->id == ui->focus)
            item(&o, &first, " state=", "focused");
        if (n->id == ui->hot)
            item(&o, &first, " state=", "hot");
        if (n->id == ui->pressed)
            item(&o, &first, " state=", "pressed");
        if ((n->kind == KUI_CHECKBOX || n->kind == KUI_SWITCH || n->kind == KUI_RADIO ||
             n->kind == KUI_SEGMENT || n->kind == KUI_DISCLOSURE) && n->p.checked)
            item(&o, &first, " state=", n->kind == KUI_DISCLOSURE ? "open" : "checked");
        if (n->kind == KUI_CRUMB && n->p.checked)
            item(&o, &first, " state=", "current");
        if ((n->kind == KUI_DAY || n->kind == KUI_SWATCH || n->kind == KUI_SHARE) &&
            n->p.checked)
            item(&o, &first, " state=", "selected");
        if (n->kind == KUI_DAY && (n->p.variant & KUI_DAY_TODAY))
            item(&o, &first, " state=", "today");
        if (n->kind == KUI_DAY && (n->p.variant & KUI_DAY_MARKED))
            item(&o, &first, " state=", "events");
        if ((n->kind == KUI_ITEM || n->kind == KUI_CELL || n->kind == KUI_TAB ||
             n->kind == KUI_NAV) && n->p.checked)
            item(&o, &first, " state=", n->kind == KUI_CELL ? "current" : "selected");
        if ((n->kind == KUI_MENU_TITLE || n->kind == KUI_DROPDOWN) && n->p.checked)
            item(&o, &first, " state=", "open");
        if (n->kind == KUI_MENU_ITEM && n->p.checked)
            item(&o, &first, " state=", n->p.variant == KUI_MENU_ITEM_CHOICE ? "selected"
                                                                              : "checked");
        if (n->kind == KUI_LIST && (n->p.flags & KUI_MULTI))
            item(&o, &first, " state=", "multiple");
        if (n->kind == KUI_HEADER && n->p.checked)
            item(&o, &first, " state=", n->p.variant ? "sorted-down" : "sorted-up");
        first = true;
        if ((n->kind == KUI_LIST || n->kind == KUI_CALENDAR || n->kind == KUI_SHAREBAR) &&
            n->p.msg != 0)
            item(&o, &first, " actions=", "choose");
        else if (kui__interactive(n) && n->p.msg != 0 && n->kind != KUI_PASSWORD)
            item(&o, &first, " actions=", n->kind == KUI_SLIDER || n->kind == KUI_SPLITTER ? "set"
                                         : n->kind == KUI_FIELD || n->kind == KUI_TEXTAREA
                                           ? "type" : n->kind == KUI_SPINBOX ? "set,step"
                                           : "press");
        if (n->kind == KUI_COMMAND && n->p.msg != 0 && !(n->p.flags & KUI_DISABLED))
            item(&o, &first, " actions=", "press");
        if (kui__focusable(n))
            item(&o, &first, " actions=", "focus");
        if (n->kind == KUI_SCROLL) {
            const struct kui_record *r = &ui->records.slots[n->record];
            addf(&o, " scroll=%d/%d", (int)r->scroll_y, (int)r->scroll_max);
        }
        addf(&o, " at=%d,%d,%d,%d", (int)n->r.x, (int)n->r.y, (int)n->r.w, (int)n->r.h);
        if (n->kind == KUI_LIST)
            addf(&o, " chosen=%d count=%u first=%u", (int)n->p.value, (unsigned)n->p.count,
                 (unsigned)n->list_first);
        if (n->kind == KUI_ITEM)
            addf(&o, " index=%d", (int)n->p.value);
        if (n->kind == KUI_SHAREBAR)    /* the chosen share's place (-1 none) */
            addf(&o, " chosen=%d", (int)n->p.value);
        if (n->kind == KUI_SHARE) {     /* its size, and how full when known */
            addf(&o, " share=%llu", (unsigned long long)n->p.share);
            if (n->p.max > 0)
                addf(&o, " used=%d/%d", (int)n->p.value, (int)n->p.max);
            if (n->p.variant == KUI_SHARE_FREE)
                adds(&o, " free");
        }
        if (n->kind == KUI_PROGRESS || n->kind == KUI_SLIDER || n->kind == KUI_SPINBOX)
            addf(&o, " value=%d/%d-%d", (int)n->p.value, (int)n->p.min, (int)n->p.max);
        if (n->kind == KUI_SPLITTER)    /* the pane before it, in points */
            addf(&o, " value=%d", (int)n->p.value);
        if (n->kind == KUI_CALENDAR) {  /* the chosen date (none: "") */
            char date[11];
            kui_date_format(n->p.value, date);
            addf(&o, " value=\"%s\"", date);
        }
        if (n->kind == KUI_FIELD || n->kind == KUI_TEXTAREA) {
            /* the text as the person sees it (a password's never) */
            const struct kui_edit *e = ui->records.slots[n->record].edit;
            adds(&o, " text=");
            if (e != NULL)
                quoted(&o, e->text, e->len);
            else
                quoted(&o, kui__text(ui, n), n->text_len);
        }
        /* TK3c: what a person reads when resting the pointer on it, and the
         * keys that press it, for agents too */
        if (n->tooltip_len > 0) {
            adds(&o, " tip=");
            quoted(&o, ui->text + n->tooltip, n->tooltip_len);
        }
        char keys[32];
        if (kui_shortcut_name(n->p.shortcut, keys, sizeof keys) > 0)
            addf(&o, " shortcut=\"%s\"", keys);
        /* TK8a: agents may not act on it (KUI_PERSON_ONLY, here or around) */
        if (kui__person_only(ui, i))
            adds(&o, " for=person");
        /* 24 December 2026, last: how far a list is scrolled (pixels), as
         * a scroll box says it - so an agent knows what is in sight */
        if (n->kind == KUI_LIST) {
            const struct kui_record *r = &ui->records.slots[n->record];
            addf(&o, " scroll=%d/%d", (int)r->scroll_y, (int)r->scroll_max);
        }
        adds(&o, "\n");
    }
    if (size > 0)
        buffer[o.length < size ? o.length : size - 1] = '\0';
    return o.length;
}
