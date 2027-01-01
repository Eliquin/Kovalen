/*
 * tabs.c - the Terminal's list of tabs. See terminal.h.
 *
 * Only the list: which tabs there are, in which order, which one is shown,
 * and what each is called. Opening a tab's shell, drawing the strip and
 * the clicks are the window's (main.c, view.c) - this part is plain data,
 * so the selftest can check it without a window or a shell.
 */
#include "kovalen.h"
#include "terminal.h"

bool tabs_add(struct tab_list *l, struct tab *t)
{
    if (l->count >= TABS_MAX || t == NULL)
        return false;
    /* Right after the active one (as browsers and Pantheon do); at the
     * end when there is none. */
    int at = l->active >= 0 && l->active < l->count ? l->active + 1 : l->count;
    for (int i = l->count; i > at; i--)
        l->tabs[i] = l->tabs[i - 1];
    l->tabs[at] = t;
    l->count++;
    l->active = at;
    return true;
}

struct tab *tabs_remove(struct tab_list *l, int index)
{
    if (index < 0 || index >= l->count)
        return NULL;
    struct tab *t = l->tabs[index];
    for (int i = index; i + 1 < l->count; i++)
        l->tabs[i] = l->tabs[i + 1];
    l->count--;
    l->tabs[l->count] = NULL;
    if (l->count == 0)
        l->active = -1;
    else if (index < l->active)
        l->active--;                    /* the same tab stays active */
    else if (l->active >= l->count)
        l->active = l->count - 1;       /* it was the last: the one left of it */
    /* (removing the active one: its right neighbour moved into its place) */
    return t;
}

void tabs_activate(struct tab_list *l, int index)
{
    if (index >= 0 && index < l->count)
        l->active = index;
}

void tabs_cycle(struct tab_list *l, int direction)
{
    if (l->count == 0)
        return;
    int next = (l->active + (direction > 0 ? 1 : -1)) % l->count;
    if (next < 0)
        next += l->count;
    l->active = next;
}

/* Copy at most n bytes of `in` into out (size bytes with its '\0') as
 * text safe to show as a title (audit 17 L2): only whole, valid UTF-8
 * characters (RFC 3629), none of the C0 or C1 controls, DEL or the bidi
 * controls that reorder what is shown (U+061C, U+200E, U+200F, U+202A-U+202E,
 * U+2066-U+2069); never a character cut at the end. A program names its
 * tab, so what it says is hostile. */
static void safe_label(char *out, size_t size, const char *in, size_t n)
{
    size_t o = 0, i = 0;
    while (i < n && in[i] != '\0') {
        uint8_t b = (uint8_t)in[i];
        size_t len;
        uint32_t c, min;
        if (b < 0x80) {
            len = 1, c = b, min = 0;
        } else if (b >= 0xC2 && b <= 0xDF) {
            len = 2, c = b & 0x1Fu, min = 0x80;
        } else if (b >= 0xE0 && b <= 0xEF) {
            len = 3, c = b & 0x0Fu, min = 0x800;
        } else if (b >= 0xF0 && b <= 0xF4) {
            len = 4, c = b & 0x07u, min = 0x10000;
        } else {
            i++;
            continue;
        }
        size_t k = 1;
        for (; k < len && i + k < n && ((uint8_t)in[i + k] & 0xC0) == 0x80; k++)
            c = (c << 6) | ((uint8_t)in[i + k] & 0x3Fu);
        if (k < len) {
            i++;                        /* cut short: dropped */
            continue;
        }
        bool bad = c < min || c < 0x20 || c == 0x7F || (c >= 0x80 && c <= 0x9F) ||
                   (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF || c == 0x061C || c == 0x200E ||
                   c == 0x200F || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
        if (!bad) {
            if (o + len + 1 > size)
                break;                  /* full: nothing cut in half */
            memcpy(out + o, in + i, len);
            o += len;
        }
        i += len;
    }
    out[o] = '\0';
}

void tab_label(const struct tab *t, char *out, size_t size)
{
    if (size == 0)
        return;
    const char *title = t->grid.title;
    if (title[0] == '\0' && t->grid.cwd[0] != '\0')
        title = t->grid.cwd;
    if (title[0] == '\0') {
        strlcpy(out, t->ended ? "Ended" : "Terminal", size);
        return;
    }
    /* A path: its last name ("/disk/docs" -> "docs"; "/" stays). */
    if (title[0] == '/') {
        size_t length = strlen(title);
        while (length > 1 && title[length - 1] == '/')
            length--;
        size_t start = length;
        while (start > 0 && title[start - 1] != '/')
            start--;
        if (start == length) {
            strlcpy(out, "/", size);
            return;
        }
        safe_label(out, size, title + start, length - start);
        return;
    }
    safe_label(out, size, title, strlen(title));
}

/* -------------------------------------------------------- selecting -- */

/* The word or line around `at`, as the unit says ([from, to)). */
static void unit_at(const struct tab *t, struct grid_pos at, enum select_unit unit,
                    struct grid_pos *from, struct grid_pos *to)
{
    if (unit == SELECT_WORDS) {
        grid_word_at(&t->grid, at, from, to);
    } else if (unit == SELECT_LINES) {
        grid_line_at(&t->grid, at.line, from, to);
    } else {
        *from = *to = at;
    }
}

void tab_select_start(struct tab *t, struct grid_pos at, enum select_unit unit)
{
    t->unit = unit;
    unit_at(t, at, unit, &t->click_from, &t->click_to);
    t->anchor = t->click_from;
    t->end = t->click_to;
    t->selecting = true;
    t->selected = unit != SELECT_CHARS;
}

void tab_select_to(struct tab *t, struct grid_pos at)
{
    struct grid_pos from, to;
    unit_at(t, at, t->unit, &from, &to);
    if (grid_pos_before(from, t->click_from)) {
        /* Backwards: from the start of that unit to the end of the first. */
        t->anchor = t->click_to;
        t->end = from;
    } else {
        t->anchor = t->click_from;
        t->end = grid_pos_before(t->click_to, to) ? to : t->click_to;
    }
    t->selected = t->anchor.line != t->end.line || t->anchor.col != t->end.col;
}

void tab_select_all(struct tab *t)
{
    t->unit = SELECT_CHARS;
    /* Up to the last line with text (or the cursor's), not the empty rows
     * below it. */
    const struct grid *g = &t->grid;
    uint64_t last = grid_top(g) + (uint64_t)g->row;
    for (uint64_t line = grid_top(g) + (uint64_t)g->rows - 1; line > last; line--) {
        const struct cell *c = grid_line(g, line);
        bool blank = true;
        for (int32_t col = 0; col < g->cols && blank; col++)
            blank = c[col].ch == ' ' || c[col].ch == 0;
        if (!blank) {
            last = line;
            break;
        }
    }
    t->anchor = t->click_from = (struct grid_pos){ grid_oldest(g), 0 };
    t->end = t->click_to = (struct grid_pos){ last, g->cols };
    t->selecting = false;
    t->selected = true;
}

bool tab_selection(const struct tab *t, struct grid_pos *from, struct grid_pos *to)
{
    if (!t->selected)
        return false;
    if (grid_pos_before(t->end, t->anchor)) {
        *from = t->end;
        *to = t->anchor;
    } else {
        *from = t->anchor;
        *to = t->end;
    }
    return true;
}
