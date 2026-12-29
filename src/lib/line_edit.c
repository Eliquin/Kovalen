/*
 * line_edit.c - editing a line of input, like a terminal shell does.
 *
 * Keys (as the console sends them, see input/tty.c):
 *
 *   Left / Right, Ctrl+B / Ctrl+F     move by one character
 *   Home / End, Ctrl+A / Ctrl+E       to the start / end of the line
 *   Backspace                         delete the character before the cursor
 *   Delete                            delete the character under the cursor
 *   Up / Down, Ctrl+P / Ctrl+N        older / newer lines from the history
 *   Ctrl+U                            delete the whole line
 *   Ctrl+K                            delete from the cursor to the end
 *   Ctrl+W                            delete the word before the cursor
 *   Ctrl+D                            on an empty line: "end of input"
 *   Enter                             done
 * and, when the program asks for them (line_edit_io):
 *   Tab                               complete the word (see line_edit.h)
 *   Ctrl+L                            clear the screen, keep the line
 *   Ctrl+R                            search the history: type a part of
 *                                     an older line; Ctrl+R again: the one
 *                                     before; Enter runs it, Ctrl+G gives
 *                                     up, any other key takes it to edit
 *
 * HOW THE SCREEN IS KEPT IN STEP
 * The editor never redraws the whole screen. It knows where the terminal's
 * cursor is (at `cursor` in the line) and changes only what must change:
 * to insert 'x' in the middle it prints 'x' plus the rest of the line, then
 * moves the cursor back over that rest (ESC [ n D). Moving right reprints
 * the characters passed over (which also works where the line wraps).
 *
 * The line is UTF-8. Every character is one screen cell wide, but may be
 * 1-4 bytes, so counts of "cells" and "bytes" differ; the helpers below
 * step over whole characters. Bytes of a character arriving one at a time
 * are collected first, and inserted together.
 */
#include "lib/line_edit.h"
#include "lib/string.h"
#include "lib/format.h"

/* ------------------------------------------------------------- utf-8 -- */

static bool is_continuation(char c)
{
    return ((unsigned char)c & 0xC0) == 0x80;
}

/* The length of the UTF-8 character a byte starts: 1-4, or 0 for a byte
 * that can't start one - a continuation, C0/C1 (always overlong) and
 * F5-FF (past U+10FFFF) (K887). */
static unsigned utf8_needed(unsigned char lead)
{
    if (lead < 0x80)
        return 1;
    if (lead >= 0xC2 && lead <= 0xDF)
        return 2;
    if ((lead & 0xF0) == 0xE0)
        return 3;
    if (lead >= 0xF0 && lead <= 0xF4)
        return 4;
    return 0;
}

/* Is s[0..n) one well-formed UTF-8 character: no overlong form, no
 * surrogate (U+D800-DFFF), nothing past U+10FFFF (K887)? The line is
 * kept as valid UTF-8, so nothing reading it later must cope with less.
 * (Unicode 15, table 3-7: the second byte's range depends on the lead.) */
static bool utf8_whole_char_ok(const char *s, size_t n)
{
    unsigned char lead = (unsigned char)s[0];
    if (n == 0 || n != utf8_needed(lead))
        return false;
    for (size_t i = 1; i < n; i++)
        if (!is_continuation(s[i]))
            return false;
    if (n < 3)
        return true;                    /* C2-DF: never overlong */
    unsigned char second = (unsigned char)s[1];
    if (lead == 0xE0 && second < 0xA0)
        return false;                   /* overlong (below U+0800) */
    if (lead == 0xED && second > 0x9F)
        return false;                   /* a surrogate */
    if (lead == 0xF0 && second < 0x90)
        return false;                   /* overlong (below U+10000) */
    if (lead == 0xF4 && second > 0x8F)
        return false;                   /* past U+10FFFF */
    return true;
}

/* Characters (screen cells) in buffer[from, to). */
static size_t cells(const struct line_editor *e, size_t from, size_t to)
{
    size_t n = 0;
    for (size_t i = from; i < to; i++)
        if (!is_continuation(e->buffer[i]))
            n++;
    return n;
}

static size_t previous_char(const struct line_editor *e, size_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && is_continuation(e->buffer[at]))
        at--;
    return at;
}

static size_t next_char(const struct line_editor *e, size_t at)
{
    if (at >= e->length)
        return e->length;
    at++;
    while (at < e->length && is_continuation(e->buffer[at]))
        at++;
    return at;
}

/* ------------------------------------------------------------ output -- */

static void out(struct line_editor *e, const char *text, size_t length)
{
    if (length > 0)
        e->io->write(text, length, e->io->context);
}

static void out_spaces(struct line_editor *e, size_t count)
{
    static const char spaces[] = "                                ";
    while (count > 0) {
        size_t piece = count < sizeof spaces - 1 ? count : sizeof spaces - 1;
        out(e, spaces, piece);
        count -= piece;
    }
}

static void move_left(struct line_editor *e, size_t count)
{
    if (count == 0)
        return;
    char sequence[24];
    size_t n = ksnprintf(sequence, sizeof sequence, "\x1b[%zuD", count);
    out(e, sequence, n);
}

/* Print the line from the cursor to the end, then `erase` blanks (to wipe
 * characters that were removed), and go back to the cursor. */
static void redraw_tail(struct line_editor *e, size_t erase)
{
    out(e, e->buffer + e->cursor, e->length - e->cursor);
    out_spaces(e, erase);
    move_left(e, cells(e, e->cursor, e->length) + erase);
}

/* --------------------------------------------------------- editing -- */

static void insert(struct line_editor *e, const char *bytes, size_t count)
{
    if (e->length + count + 1 > e->capacity)
        return;                         /* line full: ignore the key */
    memmove(e->buffer + e->cursor + count, e->buffer + e->cursor,
            e->length - e->cursor);
    memcpy(e->buffer + e->cursor, bytes, count);
    e->length += count;
    e->buffer[e->length] = '\0';
    out(e, bytes, count);
    e->cursor += count;
    redraw_tail(e, 0);
}

/* Remove buffer[from, to). The caller has already put the screen's
 * cursor at `from`. */
static void remove_range(struct line_editor *e, size_t from, size_t to)
{
    size_t removed_cells = cells(e, from, to);
    memmove(e->buffer + from, e->buffer + to, e->length - to);
    e->length -= to - from;
    e->buffer[e->length] = '\0';
    e->cursor = from;
    redraw_tail(e, removed_cells);
}

static void go_home(struct line_editor *e)
{
    move_left(e, cells(e, 0, e->cursor));
    e->cursor = 0;
}

static void go_end(struct line_editor *e)
{
    out(e, e->buffer + e->cursor, e->length - e->cursor);
    e->cursor = e->length;
}

/* Show `text` instead of the current line (history browsing, Ctrl+U). */
static void replace_line(struct line_editor *e, const char *text)
{
    size_t old_cells = cells(e, 0, e->length);
    go_home(e);
    size_t length = strlen(text);
    if (length + 1 > e->capacity) {
        /* A history line longer than this editor's buffer (a program
         * reading into a small buffer): keep as much as fits, cut at a
         * character boundary - never in the middle of a UTF-8 sequence. */
        length = e->capacity - 1;
        while (length > 0 && ((unsigned char)text[length] & 0xC0) == 0x80)
            length--;
    }
    memcpy(e->buffer, text, length);
    e->buffer[length] = '\0';
    e->length = length;
    out(e, e->buffer, length);
    e->cursor = length;
    size_t new_cells = cells(e, 0, length);
    if (old_cells > new_cells) {
        out_spaces(e, old_cells - new_cells);
        move_left(e, old_cells - new_cells);
    }
}

/* ---------------------------------------------------------- history -- */

static const char *history_entry(const struct line_history *h, unsigned back)
{
    return h->lines[(h->newest + LINE_HISTORY_MAX - back) % LINE_HISTORY_MAX];
}

void line_history_add(struct line_history *h, const char *line)
{
    size_t length = strlen(line);
    if (length == 0 || length >= LINE_HISTORY_WIDTH)
        return;                         /* nothing to keep / too long */
    if (h->count > 0 && strcmp(history_entry(h, 0), line) == 0)
        return;                         /* same as the last one */
    h->newest = (h->newest + 1) % LINE_HISTORY_MAX;
    strlcpy(h->lines[h->newest], line, LINE_HISTORY_WIDTH);
    if (h->count < LINE_HISTORY_MAX)
        h->count++;
}

/* Overwrite (a line may have held a password); volatile so the compiler
 * can't skip it. (Not secure_zero: this file is in the user library too.) */
static void wipe(void *p, size_t size)
{
    volatile char *bytes = p;
    for (size_t i = 0; i < size; i++)
        bytes[i] = 0;
}

void line_history_forget_newest(struct line_history *h)
{
    if (h->count == 0)
        return;
    wipe(h->lines[h->newest], LINE_HISTORY_WIDTH);
    h->newest = (h->newest + LINE_HISTORY_MAX - 1) % LINE_HISTORY_MAX;
    h->count--;
}

void line_history_clear(struct line_history *h)
{
    wipe(h, sizeof *h);
}

static void history_older(struct line_editor *e)
{
    struct line_history *h = e->history;
    if (h == NULL || h->count == 0)
        return;
    if (e->browsing < 0) {
        if (e->length >= LINE_HISTORY_WIDTH)
            return;                     /* can't save the draft */
        strlcpy(h->draft, e->buffer, LINE_HISTORY_WIDTH);
        e->browsing = 0;
    } else if ((unsigned)e->browsing + 1 < h->count) {
        e->browsing++;
    } else {
        return;                         /* already at the oldest */
    }
    replace_line(e, history_entry(h, (unsigned)e->browsing));
}

static void history_newer(struct line_editor *e)
{
    struct line_history *h = e->history;
    if (h == NULL || e->browsing < 0)
        return;
    if (e->browsing == 0) {
        e->browsing = -1;
        replace_line(e, h->draft);
    } else {
        e->browsing--;
        replace_line(e, history_entry(h, (unsigned)e->browsing));
    }
}

/* -------------------------------------------------------- the screen -- */

/* Print the line again after something else was printed (the prompt
 * is already there): all of it, then back to the cursor. */
static void reprint(struct line_editor *e)
{
    out(e, e->buffer, e->length);
    move_left(e, cells(e, e->cursor, e->length));
}

static void bell(struct line_editor *e)
{
    out(e, "\a", 1);
}

/* Ctrl+L: a clear screen with the prompt and the line at the top. */
static void clear_screen(struct line_editor *e)
{
    if (e->io->prompt == NULL)
        return;
    out(e, "\f", 1);
    e->io->prompt(e->io->context);
    reprint(e);
}

/* ------------------------------------------------------- completion -- */

/* Cut a length back to the start of a UTF-8 character. */
static size_t utf8_cut(const char *text, size_t length)
{
    while (length > 0 && is_continuation(text[length])) /* text[length] exists */
        length--;
    return length;
}

void line_completion_offer(struct line_completion *c, const char *text, size_t shown_from,
                           bool folder)
{
    size_t length = strlen(text);
    if (length + 2 > LINE_HISTORY_WIDTH || shown_from > length)
        return;                         /* (too long to put on a line) */
    if (length < c->word_length || memcmp(text, c->word, c->word_length) != 0)
        return;
    char full[LINE_HISTORY_WIDTH];
    memcpy(full, text, length);
    if (folder)
        full[length++] = '/';
    full[length] = '\0';

    if (c->count == 0) {
        memcpy(c->common, full, length + 1);
        c->common_length = length;
    } else {
        size_t same = 0;
        while (same < c->common_length && same < length && c->common[same] == full[same])
            same++;
        if (same < c->common_length)
            same = utf8_cut(c->common, same);
        c->common_length = same;
        c->common[same] = '\0';
    }
    c->count++;
    c->only_one_is_folder = c->count == 1 && folder;
    if (c->listed < LINE_COMPLETION_LISTED) {
        size_t shown = length - shown_from;
        if (shown > LINE_COMPLETION_NAME - 1)
            shown = utf8_cut(full + shown_from, LINE_COMPLETION_NAME - 1);
        memcpy(c->names[c->listed], full + shown_from, shown);
        c->names[c->listed][shown] = '\0';
        c->listed++;
    }
}

/* Replace buffer[from, cursor) with `text` (the cursor is at the end of
 * it afterwards). False, and nothing changed, if it doesn't fit. */
static bool replace_word(struct line_editor *e, size_t from, const char *text, size_t length)
{
    size_t to = e->cursor;
    if (e->length - (to - from) + length + 1 > e->capacity)
        return false;
    move_left(e, cells(e, from, to));
    remove_range(e, from, to);          /* (puts the cursor at `from`) */
    if (length > 0)
        insert(e, text, length);
    return true;
}

/* The second Tab: the choices, in columns (a terminal is at least 80
 * wide), sorted; then the prompt and the line again below them. */
static void list_choices(struct line_editor *e, struct line_completion *c)
{
    /* Sort the names (a few dozen: insertion sort is plenty). */
    for (unsigned i = 1; i < c->listed; i++) {
        char name[LINE_COMPLETION_NAME];
        memcpy(name, c->names[i], sizeof name);
        unsigned j = i;
        while (j > 0 && strcmp(c->names[j - 1], name) > 0) {
            memcpy(c->names[j], c->names[j - 1], sizeof name);
            j--;
        }
        memcpy(c->names[j], name, sizeof name);
    }
    size_t widest = 1;
    for (unsigned i = 0; i < c->listed; i++) {
        size_t w = 0;
        for (const char *p = c->names[i]; *p; p++)
            if (!is_continuation(*p))
                w++;
        if (w > widest)
            widest = w;
    }
    size_t columns = 78 / (widest + 2);
    if (columns == 0)
        columns = 1;
    out(e, "\n", 1);
    for (unsigned i = 0; i < c->listed; i++) {
        const char *name = c->names[i];
        size_t bytes = strlen(name), w = 0;
        for (size_t k = 0; k < bytes; k++)
            if (!is_continuation(name[k]))
                w++;
        out(e, name, bytes);
        bool last_in_row = (i + 1) % columns == 0 || i + 1 == c->listed;
        if (last_in_row)
            out(e, "\n", 1);
        else
            out_spaces(e, widest + 2 - w);
    }
    if (c->count > c->listed) {
        char more[48];
        size_t n = ksnprintf(more, sizeof more, "... and %u more\n", c->count - c->listed);
        out(e, more, n);
    }
    e->io->prompt(e->io->context);
    reprint(e);
}

static void complete(struct line_editor *e, bool second_tab)
{
    struct line_completion *c = e->io->completion;
    if (e->io->complete == NULL || c == NULL)
        return;
    /* The word: from after the last space outside "quotes" to the cursor. */
    size_t start = 0;
    bool quoted = false;
    for (size_t i = 0; i < e->cursor; i++) {
        if (e->buffer[i] == '"')
            quoted = !quoted;
        else if (e->buffer[i] == ' ' && !quoted)
            start = i + 1;
    }
    bool opened = e->buffer[start] == '"' && start < e->cursor;
    size_t word_from = start + (opened ? 1 : 0);
    /* c->word holds LINE_HISTORY_WIDTH bytes, but a program's line may be
     * longer than that (the editor takes any capacity): a word that long
     * is not completed. Nothing completes to it anyway - an offered text
     * must fit a line of LINE_HISTORY_WIDTH (line_completion_offer). */
    if (e->cursor - word_from >= LINE_HISTORY_WIDTH) {
        bell(e);
        return;
    }
    c->word_length = 0;
    for (size_t i = word_from; i < e->cursor; i++)
        if (e->buffer[i] != '"')        /* ("a b"c is the word a bc) */
            c->word[c->word_length++] = e->buffer[i];
    c->word[c->word_length] = '\0';
    c->count = 0;
    c->listed = 0;
    c->common_length = 0;
    c->common[0] = '\0';
    c->only_one_is_folder = false;
    e->io->complete(c, e->buffer, start, e->io->context);

    if (c->count == 0) {
        bell(e);
        return;
    }
    /* What goes in place of the word. */
    char text[LINE_HISTORY_WIDTH + 4];
    size_t n = 0;
    bool quote = opened || strchr(c->common, ' ') != NULL;
    if (quote)
        text[n++] = '"';
    memcpy(text + n, c->common, c->common_length);
    n += c->common_length;
    if (c->count == 1 && !c->only_one_is_folder) {
        if (quote)
            text[n++] = '"';
        text[n++] = ' ';
    }
    if (c->count == 1 || c->common_length > c->word_length) {
        if (!replace_word(e, start, text, n))
            bell(e);                    /* the line is full */
        return;
    }
    /* Several, and nothing to add. */
    if (second_tab && e->io->prompt != NULL) {
        list_choices(e, c);
    } else {
        bell(e);
        e->tabbed = true;
    }
}

/* ---------------------------------------------------- history search -- */

/* Search from `back` (how far back in the history) towards older lines
 * for one containing the search text. */
static int search_from(const struct line_editor *e, unsigned back)
{
    const struct line_history *h = e->history;
    for (unsigned i = back; i < h->count; i++) {
        const char *entry = history_entry(h, i);
        size_t length = strlen(entry);
        for (size_t at = 0; at + e->search_length <= length; at++)
            if (memcmp(entry + at, e->search, e->search_length) == 0)
                return (int)i;
    }
    return -1;
}

/* Show "(search)'tex': matching line" where the line was. The screen's
 * cursor stays at its end. */
static void search_show(struct line_editor *e, bool failed)
{
    char view[LINE_SEARCH_MAX + LINE_HISTORY_WIDTH + 32];
    size_t n = 0;
    const char *head = failed ? "(failed search)'" : "(search)'";
    size_t head_length = strlen(head);
    memcpy(view + n, head, head_length);
    n += head_length;
    memcpy(view + n, e->search, e->search_length);
    n += e->search_length;
    memcpy(view + n, "': ", 3);
    n += 3;
    if (e->search_hit >= 0) {
        const char *entry = history_entry(e->history, (unsigned)e->search_hit);
        size_t length = strlen(entry);
        memcpy(view + n, entry, length);
        n += length;
    }
    size_t shown = 0;
    for (size_t i = 0; i < n; i++)
        if (!is_continuation(view[i]))
            shown++;
    move_left(e, e->search_shown);
    out(e, view, n);
    size_t before = e->search_shown > e->search_erase ? e->search_shown : e->search_erase;
    if (before > shown) {
        out_spaces(e, before - shown);
        move_left(e, before - shown);
    }
    e->search_shown = shown;
    e->search_erase = 0;
}

static void search_start(struct line_editor *e)
{
    if (e->history == NULL || e->history->count == 0) {
        bell(e);
        return;
    }
    if (e->length >= LINE_HISTORY_WIDTH)
        return;                         /* can't keep the line to go back to */
    strlcpy(e->history->draft, e->buffer, LINE_HISTORY_WIDTH);
    move_left(e, cells(e, 0, e->cursor));
    e->searching = true;
    e->search_length = 0;
    e->search_hit = -1;
    e->search_shown = 0;
    e->search_erase = cells(e, 0, e->length);
    search_show(e, false);
}

/* Leave the search with `text` as the line, the cursor at its end. */
static void search_end(struct line_editor *e, const char *text)
{
    size_t length = strlen(text);
    if (length + 1 > e->capacity)
        length = utf8_cut(text, e->capacity - 1);
    memmove(e->buffer, text, length);
    e->buffer[length] = '\0';
    e->length = e->cursor = length;
    move_left(e, e->search_shown);
    out(e, e->buffer, length);
    size_t shown = cells(e, 0, length);
    if (e->search_shown > shown) {
        out_spaces(e, e->search_shown - shown);
        move_left(e, e->search_shown - shown);
    }
    e->searching = false;
    e->browsing = -1;
}

static void search_accept(struct line_editor *e)
{
    char line[LINE_HISTORY_WIDTH];
    strlcpy(line, e->search_hit >= 0 ? history_entry(e->history, (unsigned)e->search_hit)
                                     : e->history->draft, sizeof line);
    search_end(e, line);
}

/* A byte while searching. True if it was used up; false: the search is
 * over and the byte must be handled as usual. */
static bool search_feed(struct line_editor *e, unsigned char c)
{
    switch (c) {
    case 0x12:                                  /* Ctrl+R: the one before */
        if (e->search_hit >= 0 && e->search_length > 0) {
            int older = search_from(e, (unsigned)e->search_hit + 1);
            if (older >= 0)
                e->search_hit = older;
            search_show(e, older < 0);
            if (older < 0)
                bell(e);
        }
        return true;
    case 0x07: {                                /* Ctrl+G: give up */
        char line[LINE_HISTORY_WIDTH];
        strlcpy(line, e->history->draft, sizeof line);
        search_end(e, line);
        return true;
    }
    case '\b':
    case 0x7F:
        if (e->search_length > 0) {
            e->search_length = utf8_cut(e->search, e->search_length - 1);
            e->search_hit = e->search_length > 0 ? search_from(e, 0) : -1;
            search_show(e, false);
        }
        return true;
    default:
        break;
    }
    if (c >= 0x20 && c != 0x7F) {
        /* Part of the search text (UTF-8, checked below). */
        if (e->search_length + 1 >= LINE_SEARCH_MAX)
            return true;
        /* Search (and show) only whole characters: a multi-byte one
         * waits for its rest. A byte that can't go on (or start) one, and
         * a finished one that is malformed (overlong, a surrogate, past
         * U+10FFFF), is dropped with what it belonged to (K887). */
        size_t start = e->search_length;        /* an unfinished one's lead */
        for (size_t back = 1; back <= 3 && back <= e->search_length; back++) {
            unsigned char b = (unsigned char)e->search[e->search_length - back];
            if (!is_continuation((char)b)) {
                if (utf8_needed(b) > back)
                    start = e->search_length - back;
                break;
            }
        }
        if (start < e->search_length && !is_continuation((char)c)) {
            e->search_length = start;           /* cut short: drop it */
            bell(e);
            start = e->search_length;
        }
        if (start == e->search_length && utf8_needed((unsigned char)c) == 0) {
            bell(e);                            /* can start nothing */
            return true;
        }
        e->search[e->search_length++] = (char)c;
        size_t have = e->search_length - start;
        size_t needed = utf8_needed((unsigned char)e->search[start]);
        if (have < needed)
            return true;
        if (!utf8_whole_char_ok(e->search + start, have)) {
            e->search_length = start;
            bell(e);
            return true;
        }
        int hit = search_from(e, e->search_hit >= 0 ? (unsigned)e->search_hit : 0);
        if (hit >= 0)
            e->search_hit = hit;
        search_show(e, hit < 0);
        if (hit < 0)
            bell(e);
        return true;
    }
    /* Anything else (Enter, an arrow, Ctrl+A, ...): take the line found. */
    search_accept(e);
    return false;
}

/* ------------------------------------------------------------- keys -- */

enum action {
    ACT_NONE, ACT_LEFT, ACT_RIGHT, ACT_HOME, ACT_END, ACT_UP, ACT_DOWN,
    ACT_DELETE,
};

static void perform(struct line_editor *e, enum action action)
{
    switch (action) {
    case ACT_LEFT:
        if (e->cursor > 0) {
            e->cursor = previous_char(e, e->cursor);
            move_left(e, 1);
        }
        break;
    case ACT_RIGHT:
        if (e->cursor < e->length) {
            size_t next = next_char(e, e->cursor);
            out(e, e->buffer + e->cursor, next - e->cursor);
            e->cursor = next;
        }
        break;
    case ACT_HOME:   go_home(e);       break;
    case ACT_END:    go_end(e);        break;
    case ACT_UP:     history_older(e); break;
    case ACT_DOWN:   history_newer(e); break;
    case ACT_DELETE:
        if (e->cursor < e->length)
            remove_range(e, e->cursor, next_char(e, e->cursor));
        break;
    case ACT_NONE:
        break;
    }
}

/* The end of an escape sequence: which key was it? */
static enum action escape_action(int kind, unsigned number, char final)
{
    if (kind == 2 && final == '~') {
        switch (number) {
        case 1: case 7: return ACT_HOME;
        case 4: case 8: return ACT_END;
        case 3:         return ACT_DELETE;
        default:        return ACT_NONE;
        }
    }
    switch (final) {
    case 'A': return ACT_UP;
    case 'B': return ACT_DOWN;
    case 'C': return ACT_RIGHT;
    case 'D': return ACT_LEFT;
    case 'H': return ACT_HOME;
    case 'F': return ACT_END;
    default:  return ACT_NONE;
    }
}

void line_edit_start(struct line_editor *e, char *buffer, size_t capacity,
                     struct line_history *history, const struct line_edit_io *io)
{
    memset(e, 0, sizeof *e);
    e->buffer = buffer;
    e->capacity = capacity;
    e->history = history;
    e->io = io;
    e->browsing = -1;
    if (capacity > 0)
        buffer[0] = '\0';
}

enum line_edit_result line_edit_feed(struct line_editor *e, char byte)
{
    unsigned char c = (unsigned char)byte;
    if (e->capacity == 0)
        return LINE_EDIT_DONE;
    if (e->searching && e->escape == 0 && search_feed(e, c))
        return LINE_EDIT_CONTINUE;
    /* A Tab right after a Tab that did nothing lists the choices. */
    bool second_tab = e->tabbed && c == '\t';
    if (e->escape == 0 && e->pending_needed == 0)
        e->tabbed = false;

    /* Inside an escape sequence. */
    if (e->escape == 1) {
        if (c == '[') {
            e->escape = 2;
            e->escape_number = 0;
        } else if (c == 'O') {
            e->escape = 3;
        } else {
            e->escape = 0;              /* Alt+key or a lone Esc: ignored */
        }
        return LINE_EDIT_CONTINUE;
    }
    if (e->escape >= 2) {
        if (e->escape == 2 && c >= '0' && c <= '9') {
            if (e->escape_number < 1000)
                e->escape_number = e->escape_number * 10 + (c - '0');
            return LINE_EDIT_CONTINUE;
        }
        if (e->escape == 2 && c == ';') {
            e->escape_number = 0;       /* modifiers (Ctrl+arrow): ignored */
            return LINE_EDIT_CONTINUE;
        }
        int kind = e->escape;
        e->escape = 0;
        if (c >= 0x40 && c <= 0x7E)
            perform(e, escape_action(kind, e->escape_number, (char)c));
        return LINE_EDIT_CONTINUE;
    }

    /* A multi-byte UTF-8 character arriving. */
    if (e->pending_needed > 0) {
        if (is_continuation((char)c)) {
            e->pending[e->pending_length++] = (char)c;
            if (e->pending_length == e->pending_needed) {
                e->pending_needed = 0;
                /* Overlong, a surrogate, past U+10FFFF: dropped (K887). */
                if (utf8_whole_char_ok(e->pending, e->pending_length))
                    insert(e, e->pending, e->pending_length);
                else
                    bell(e);
            }
            return LINE_EDIT_CONTINUE;
        }
        e->pending_needed = 0;          /* broken: drop it, go on */
    }
    if (c >= 0x80) {
        unsigned needed = utf8_needed((unsigned char)c);
        if (needed != 0) {
            e->pending[0] = (char)c;
            e->pending_length = 1;
            e->pending_needed = needed;
        }
        return LINE_EDIT_CONTINUE;      /* (a stray byte is dropped) */
    }

    switch (c) {
    case '\n':
    case '\r':
        go_end(e);
        out(e, "\n", 1);
        e->buffer[e->length] = '\0';
        if (e->history != NULL)
            line_history_add(e->history, e->buffer);
        return LINE_EDIT_DONE;
    case 0x1B:
        e->escape = 1;
        break;
    case '\b':
    case 0x7F:
        if (e->cursor > 0) {
            size_t start = previous_char(e, e->cursor);
            move_left(e, 1);
            remove_range(e, start, e->cursor);
        }
        break;
    case 0x01: perform(e, ACT_HOME);  break;    /* Ctrl+A */
    case 0x02: perform(e, ACT_LEFT);  break;    /* Ctrl+B */
    case 0x05: perform(e, ACT_END);   break;    /* Ctrl+E */
    case 0x06: perform(e, ACT_RIGHT); break;    /* Ctrl+F */
    case 0x0E: perform(e, ACT_DOWN);  break;    /* Ctrl+N */
    case 0x10: perform(e, ACT_UP);    break;    /* Ctrl+P */
    case 0x04:                                  /* Ctrl+D */
        if (e->length == 0)
            return LINE_EDIT_END_OF_INPUT;
        perform(e, ACT_DELETE);
        break;
    case 0x0B: {                                /* Ctrl+K */
        size_t removed = cells(e, e->cursor, e->length);
        e->length = e->cursor;
        e->buffer[e->length] = '\0';
        out_spaces(e, removed);
        move_left(e, removed);
        break;
    }
    case 0x15:                                  /* Ctrl+U */
        replace_line(e, "");
        break;
    case '\t':
        complete(e, second_tab);
        break;
    case 0x0C:                                  /* Ctrl+L */
        clear_screen(e);
        break;
    case 0x12:                                  /* Ctrl+R */
        search_start(e);
        break;
    case 0x17: {                                /* Ctrl+W */
        size_t start = e->cursor;
        while (start > 0 && e->buffer[start - 1] == ' ')
            start--;
        while (start > 0 && e->buffer[start - 1] != ' ')
            start--;
        if (start < e->cursor) {
            move_left(e, cells(e, start, e->cursor));
            remove_range(e, start, e->cursor);
        }
        break;
    }
    default:
        if (c >= 0x20) {
            char ch = (char)c;
            insert(e, &ch, 1);
        }
        /* Other control characters: ignored. */
        break;
    }
    return LINE_EDIT_CONTINUE;
}
