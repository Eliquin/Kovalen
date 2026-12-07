/*
 * columns.c - columns and wrapped rows, fast even in enormous lines.
 *
 * The editor draws on a grid: a character is one column, a tab reaches
 * the next tab stop. Which column a position is in - for the caret, the
 * status bar, Up/Down, the mouse, painting a line scrolled sideways -
 * can only be found by walking the line from its start, because tabs and
 * multi-byte UTF-8 characters make the width of the text before it
 * unknown until it is looked at.
 *
 * WALKING FAST
 * Most text is plain ASCII without tabs: every byte one column. The walk
 * skips such runs eight bytes at a time (np_simple_prefix) and only
 * decodes characters one by one where there is a tab or a non-ASCII byte.
 *
 * CHECKPOINTS FOR LONG LINES
 * Even a fast walk over a 10 MB line is too slow to do on every key
 * press. For lines of COL_CACHE_MIN bytes or more, a slot of the cache
 * (struct col_cache, notepad.h) remembers the column every COL_STEP
 * bytes, recorded as walks pass them; a later walk starts at the nearest
 * checkpoint before its target, so it is never longer than COL_STEP plus
 * the distance to the target. The same slot remembers where every
 * ROW_STEP-th wrapped row starts, so word wrap is just as cheap.
 *
 * EDITS (columns_edit) keep what is still true: checkpoints of lines
 * before the edit are untouched, those of lines after it move with the
 * text, and in the edited line itself the checkpoints before the edit
 * stay. Only what the edit could have changed is forgotten - and found
 * again by the next walk that needs it.
 *
 * Memory for checkpoints comes from np_malloc; when there is none, the
 * walk simply runs without recording: slower, never wrong.
 */
#include "notepad.h"

/* The cache lives inside the document, but filling it is not a change of
 * the document: the query functions take a const document and update
 * the cache through this. */
static struct col_cache *cache_of(const struct document *doc)
{
    return (struct col_cache *)&doc->columns;
}

static inline size_t char_width(uint32_t c, size_t col, size_t tab)
{
    return c == '\t' ? tab - col % tab : 1;
}

/* --------------------------------------------------------------- slots -- */

static void slot_clear(struct col_slot *s)
{
    s->valid = false;
    s->point_count = 0;
    s->row_count = 0;
    s->width_known = s->width_exact = false;
    s->wrap_total_known = false;
    s->wrap_width = 0;
}

void columns_reset(struct document *doc)
{
    for (int i = 0; i < COL_SLOTS; i++)
        slot_clear(&doc->columns.slots[i]);
}

void columns_free(struct document *doc)
{
    for (int i = 0; i < COL_SLOTS; i++) {
        free(doc->columns.slots[i].points);
        free(doc->columns.slots[i].rows);
    }
    memset(&doc->columns, 0, sizeof doc->columns);
}

/*
 * The slot of a long line, made if needed (NULL for a short line). A slot
 * whose recorded start or end no longer matches the text is stale - it
 * can't be after columns_edit, but a wrong column is a visible bug, so it
 * is checked: two comparisons.
 */
static struct col_slot *slot_for(const struct document *doc, size_t line, size_t start,
                                 size_t end)
{
    if (end - start < COL_CACHE_MIN)
        return NULL;
    struct col_cache *cache = cache_of(doc);
    struct col_slot *victim = NULL;
    for (int i = 0; i < COL_SLOTS; i++) {
        struct col_slot *s = &cache->slots[i];
        if (s->valid && s->line == line) {
            if (s->start == start && s->end == end) {
                s->used = ++cache->clock;
                return s;
            }
            slot_clear(s);
        }
        if (!s->valid) {
            if (victim == NULL || victim->valid)
                victim = s;
        } else if (victim == NULL || (victim->valid && s->used < victim->used)) {
            victim = s;
        }
    }
    slot_clear(victim);
    victim->valid = true;
    victim->line = line;
    victim->start = start;
    victim->end = end;
    victim->used = ++cache->clock;
    return victim;
}

static bool add_point(struct col_slot *s, size_t pos, size_t col)
{
    if (s->point_count == s->point_capacity) {
        size_t capacity = s->point_capacity ? s->point_capacity * 2 : 64;
        struct col_point *p = np_realloc(s->points, capacity * sizeof *p);
        if (p == NULL)
            return false;
        s->points = p;
        s->point_capacity = capacity;
    }
    s->points[s->point_count++] = (struct col_point){ pos, col };
    return true;
}

static bool add_row(struct col_slot *s, size_t row, size_t pos)
{
    if (s->row_count == s->row_capacity) {
        size_t capacity = s->row_capacity ? s->row_capacity * 2 : 64;
        struct row_point *p = np_realloc(s->rows, capacity * sizeof *p);
        if (p == NULL)
            return false;
        s->rows = p;
        s->row_capacity = capacity;
    }
    s->rows[s->row_count++] = (struct row_point){ row, pos };
    return true;
}

/* ---------------------------------------------------------------- walk -- */

/*
 * Walk a line forward from (pos, col) - a character boundary - and stop
 * at `limit` (a position), or before the first character that would end
 * past `column` (SIZE_MAX: no column limit). Returns where it stopped; the
 * column there in *out_col. With `slot` (and only when starting at its
 * last checkpoint), the checkpoints passed on the way are recorded.
 */
static size_t walk(const struct document *doc, struct col_slot *slot, size_t pos, size_t col,
                   size_t limit, size_t column, size_t *out_col)
{
    const struct text_buffer *tb = &doc->text;
    size_t tab = doc->tab_width;
    size_t mark = slot != NULL ? slot->start + (slot->point_count + 1) * COL_STEP : SIZE_MAX;
    while (pos < limit) {
        if (pos >= mark) {
            if (!add_point(slot, pos, col)) {
                slot = NULL;
                mark = SIZE_MAX;
            } else {
                mark = slot->start + (slot->point_count + 1) * COL_STEP;
            }
        }
        size_t n;
        const char *p = tb_chunk(tb, pos, &n);
        if (n == 0)
            break;
        if (n > limit - pos)
            n = limit - pos;
        if (n > mark - pos)
            n = mark - pos;             /* stop at the checkpoint to record it */
        size_t k = np_simple_prefix(p, n);
        if (column != SIZE_MAX && k > column - col)
            k = column - col;
        pos += k;
        col += k;
        if (k == n)
            continue;
        /* A tab, a non-ASCII character, or the column limit. */
        size_t size;
        uint32_t c = tb_char(tb, pos, &size);
        if (size == 0)
            break;
        size_t w = char_width(c, col, tab);
        if (column != SIZE_MAX && col + w > column)
            break;
        col += w;
        pos += size;
    }
    *out_col = col;
    return pos;
}

/* The checkpoint to start from to reach `pos`: (start, 0) or the last
 * one at or before it. *frontier: it is the slot's last (or there are
 * none), so a walk from it should record. */
static struct col_point start_for_pos(const struct col_slot *s, size_t pos, bool *frontier)
{
    size_t low = 0, high = s->point_count;     /* the first point > pos */
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (s->points[mid].pos <= pos)
            low = mid + 1;
        else
            high = mid;
    }
    *frontier = low == s->point_count;
    return low == 0 ? (struct col_point){ s->start, 0 } : s->points[low - 1];
}

static struct col_point start_for_column(const struct col_slot *s, size_t column, bool *frontier)
{
    size_t low = 0, high = s->point_count;     /* the first point with col > column */
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (s->points[mid].col <= column)
            low = mid + 1;
        else
            high = mid;
    }
    *frontier = low == s->point_count;
    return low == 0 ? (struct col_point){ s->start, 0 } : s->points[low - 1];
}

/* ------------------------------------------------------------- columns -- */

size_t doc_columns_between(const struct document *doc, size_t start, size_t end, size_t col)
{
    size_t out;
    walk(doc, NULL, start, col, end, SIZE_MAX, &out);
    return out;
}

size_t doc_column(const struct document *doc, size_t pos)
{
    const struct text_buffer *tb = &doc->text;
    if (pos > tb_length(tb))
        pos = tb_length(tb);
    size_t line = tb_line_of(tb, pos);
    size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line);
    struct col_slot *s = slot_for(doc, line, start, end);
    if (s == NULL)
        return doc_columns_between(doc, start, pos, 0);
    bool frontier;
    struct col_point from = start_for_pos(s, pos, &frontier);
    size_t col;
    walk(doc, frontier ? s : NULL, from.pos, from.col, pos, SIZE_MAX, &col);
    return col;
}

size_t doc_pos_at_column(const struct document *doc, size_t line, size_t column, bool nearest)
{
    const struct text_buffer *tb = &doc->text;
    size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line);
    struct col_slot *s = slot_for(doc, line, start, end);
    struct col_point from = { start, 0 };
    bool frontier = false;
    if (s != NULL)
        from = start_for_column(s, column, &frontier);
    size_t col;
    size_t pos = walk(doc, frontier ? s : NULL, from.pos, from.col, end, column, &col);
    if (nearest && pos < end && col < column) {
        /* `column` falls inside the next character: the nearer edge. */
        size_t size;
        uint32_t c = tb_char(tb, pos, &size);
        size_t next = col + char_width(c, col, doc->tab_width);
        if (next - column < column - col)
            return pos + size;
    }
    return pos;
}

size_t doc_line_columns(const struct document *doc, size_t line)
{
    const struct text_buffer *tb = &doc->text;
    size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line);
    struct col_slot *s = slot_for(doc, line, start, end);
    if (s == NULL)
        return doc_columns_between(doc, start, end, 0);
    if (s->width_known && s->width_exact)
        return s->width;
    bool frontier;
    struct col_point from = start_for_pos(s, end, &frontier);
    size_t col;
    walk(doc, frontier ? s : NULL, from.pos, from.col, end, SIZE_MAX, &col);
    s->width = col;
    s->width_known = s->width_exact = true;
    return col;
}

/*
 * After an edit of a long line, its width is known only as an upper
 * bound (columns_edit). For the horizontal scrollbar an upper bound is
 * enough until the user pauses, and walking a 10 MB line on every key
 * press is exactly what this file exists to avoid.
 */
size_t doc_line_columns_bound(const struct document *doc, size_t line, bool *exact)
{
    const struct text_buffer *tb = &doc->text;
    size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line);
    struct col_slot *s = slot_for(doc, line, start, end);
    if (s != NULL && s->width_known && !s->width_exact) {
        *exact = false;
        return s->width;
    }
    *exact = true;
    return doc_line_columns(doc, line);
}

/* ------------------------------------------------------- the widest -- */

bool doc_recount_widest_step(struct document *doc, size_t budget)
{
    const struct text_buffer *tb = &doc->text;
    size_t lines = tb_lines(tb), done = 0;
    if (doc->widest_scan_line > lines)
        doc->widest_scan_line = lines;
    while (doc->widest_scan_line < lines && done < budget) {
        size_t line = doc->widest_scan_line++;
        size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line);
        size_t c;
        /* A long line's known width is reused; otherwise walk it without
         * taking a cache slot - a scan of the whole text would push out
         * the lines actually in use. Plain lines are their length. */
        size_t simple = 0;
        if (end - start < 4096) {
            size_t n;
            const char *p = tb_chunk(tb, start, &n);
            if (n >= end - start)
                simple = np_simple_prefix(p, end - start);
        }
        if (simple == end - start) {
            c = simple;
        } else {
            struct col_slot *s = NULL;
            if (end - start >= COL_CACHE_MIN)
                for (int i = 0; i < COL_SLOTS; i++)
                    if (doc->columns.slots[i].valid && doc->columns.slots[i].line == line &&
                        doc->columns.slots[i].start == start && doc->columns.slots[i].end == end)
                        s = &doc->columns.slots[i];
            if (s != NULL && s->width_known && s->width_exact)
                c = s->width;
            else
                c = doc_columns_between(doc, start, end, 0);
        }
        if (c > doc->widest_scan_max)
            doc->widest_scan_max = c;
        done += end - start + 16;           /* lines cost a little each, too */
    }
    if (doc->widest_scan_max > doc->widest)
        doc->widest = doc->widest_scan_max; /* grows while the scan runs */
    if (doc->widest_scan_line < lines)
        return false;
    doc->widest = doc->widest_scan_max;
    doc->widest_stale = false;
    doc->widest_scan_line = 0;
    doc->widest_scan_max = 0;
    return true;
}

void doc_recount_widest(struct document *doc)
{
    doc->widest_scan_line = 0;
    doc->widest_scan_max = 0;
    doc_recount_widest_step(doc, SIZE_MAX);
}

void doc_set_tab_width(struct document *doc, size_t width)
{
    if (width < 1)
        width = 1;
    if (width > TAB_WIDTH_MAX)
        width = TAB_WIDTH_MAX;
    if (width == doc->tab_width)
        return;
    doc->tab_width = width;
    columns_reset(doc);
    doc->widest_stale = true;
    doc->widest_scan_line = 0;
    doc->widest_scan_max = 0;
    doc->goal_column = -1;
}

/* ----------------------------------------------------------- word wrap -- */

/*
 * One row: from row_start, take characters while they fit in `width`
 * columns. The row ends after the last blank that fits - so words are not
 * cut - or, for a word longer than a whole row, right where it overflows.
 * A blank that overflows may hang past the edge (it is invisible) so the
 * next row starts with the next word. Tabs are measured from the row's
 * start. Each row takes at least one character, so walking rows always
 * advances.
 */
size_t doc_wrap_row_end(const struct document *doc, size_t row_start, size_t line_end,
                        int32_t width)
{
    const struct text_buffer *tb = &doc->text;
    size_t tab = doc->tab_width, w = width > 0 ? (size_t)width : 1;
    size_t pos = row_start, col = 0, brk = 0;  /* brk: after the last blank (0: none) */
    while (pos < line_end) {
        size_t n;
        const char *p = tb_chunk(tb, pos, &n);
        if (n == 0)
            break;
        if (n > line_end - pos)
            n = line_end - pos;
        size_t k = np_simple_prefix(p, n);
        size_t room = w - col;
        if (k > room) {
            /* The row ends inside this run of plain characters. */
            const char *space = room > 0 ? np_find_byte_back(p, room, ' ') : NULL;
            if (space != NULL)
                return pos + (size_t)(space - p) + 1;
            if (p[room] == ' ')
                return pos + room + 1;          /* hang the overflowing blank */
            if (brk != 0)
                return brk;
            return room > 0 ? pos + room : pos;
        }
        if (k > 0) {
            const char *space = np_find_byte_back(p, k, ' ');
            if (space != NULL)
                brk = pos + (size_t)(space - p) + 1;
            pos += k;
            col += k;
            if (k == n)
                continue;
        }
        size_t size;
        uint32_t c = tb_char(tb, pos, &size);
        if (size == 0)
            break;
        size_t cw = char_width(c, col, tab);
        if (col + cw > w && col > 0) {
            if (c == '\t')
                return pos + size;              /* hang the tab */
            return brk != 0 ? brk : pos;
        }
        col += cw;
        pos += size;
        if (c == '\t' || c == 0x3000)
            brk = pos;
    }
    return line_end;
}

/* Get a slot ready for rows of this width. */
static void slot_wrap_width(struct col_slot *s, int32_t width)
{
    if (s->wrap_width != width) {
        s->wrap_width = width;
        s->row_count = 0;
        s->wrap_total_known = false;
    }
}

/*
 * Walk rows from (row, pos) - a row start - while `go_on` says so;
 * recording every ROW_STEP-th row when starting at the slot's last
 * checkpoint. Returns the row reached; *pos its start. Stops at the last
 * row of the line (and then records the total, if recording).
 */
enum row_target { TO_ROW, TO_POS, TO_END };

static size_t walk_rows(const struct document *doc, struct col_slot *slot, size_t row, size_t *pos,
                        size_t end, int32_t width, enum row_target target, size_t value)
{
    size_t p = *pos;
    for (;;) {
        if (target == TO_ROW && row >= value)
            break;
        size_t next = doc_wrap_row_end(doc, p, end, width);
        if (next >= end) {
            if (slot != NULL) {
                slot->wrap_total = row + 1;
                slot->wrap_total_known = true;
            }
            if (target == TO_ROW) {
                *pos = SIZE_MAX;        /* the line has no row `value` */
                return row;
            }
            break;
        }
        if (target == TO_POS && value < next)
            break;
        p = next;
        row++;
        if (slot != NULL && row % ROW_STEP == 0 && row / ROW_STEP == slot->row_count + 1 &&
            !add_row(slot, row, p))
            slot = NULL;
    }
    *pos = p;
    return row;
}

/* The row checkpoint to start from: (0, start) or the last one at or
 * before the target. *frontier: it is the slot's last one. */
static struct row_point row_start_point(const struct col_slot *s, size_t start,
                                        enum row_target target, size_t value, bool *frontier)
{
    size_t low = 0, high = s->row_count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        size_t key = target == TO_ROW ? s->rows[mid].row : s->rows[mid].pos;
        if (target == TO_END || key <= value)
            low = mid + 1;
        else
            high = mid;
    }
    *frontier = low == s->row_count;
    return low == 0 ? (struct row_point){ 0, start } : s->rows[low - 1];
}

static size_t rows_query(const struct document *doc, size_t line, int32_t width,
                         enum row_target target, size_t value, size_t *pos_out)
{
    const struct text_buffer *tb = &doc->text;
    size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line);
    struct col_slot *s = slot_for(doc, line, start, end);
    struct row_point from = { 0, start };
    bool frontier = false;
    if (s != NULL) {
        slot_wrap_width(s, width);
        if (target == TO_END && s->wrap_total_known) {
            *pos_out = SIZE_MAX;
            return s->wrap_total;
        }
        from = row_start_point(s, start, target, value, &frontier);
    }
    size_t pos = from.pos;
    size_t row = walk_rows(doc, frontier ? s : NULL, from.row, &pos, end, width, target, value);
    *pos_out = pos;
    return row;
}

size_t doc_wrap_row_start(const struct document *doc, size_t line, size_t row, int32_t width)
{
    size_t pos;
    rows_query(doc, line, width, TO_ROW, row, &pos);
    return pos;
}

size_t doc_wrap_locate(const struct document *doc, size_t pos, int32_t width, size_t *row_start)
{
    size_t line = tb_line_of(&doc->text, pos);
    return rows_query(doc, line, width, TO_POS, pos, row_start);
}

size_t doc_wrap_rows(const struct document *doc, size_t line, int32_t width)
{
    size_t pos;
    return rows_query(doc, line, width, TO_END, 0, &pos) + (pos == SIZE_MAX ? 0 : 1);
}

/* --------------------------------------------------------------- edits -- */

/* Columns `text` can add at most: one per character, a whole tab stop
 * per tab. */
static size_t columns_upper_bound(const char *text, size_t length, size_t tab)
{
    size_t c = 0;
    for (size_t i = 0; i < length; i++) {
        uint8_t b = (uint8_t)text[i];
        if (b == '\t')
            c += tab;
        else if ((b & 0xC0) != 0x80)
            c++;
    }
    return c;
}

void columns_edit(struct document *doc, size_t from, size_t removed, const char *text,
                  size_t length, size_t removed_newlines, size_t added_newlines)
{
    size_t to = from + removed;
    for (int i = 0; i < COL_SLOTS; i++) {
        struct col_slot *s = &doc->columns.slots[i];
        if (!s->valid || from > s->end)
            continue;                       /* before the edit: unchanged */
        if (s->start > 0 && to <= s->start - 1) {
            /* After the edit: the same text, moved. */
            s->start = s->start - removed + length;
            s->end = s->end - removed + length;
            s->line = s->line - removed_newlines + added_newlines;
            for (size_t k = 0; k < s->point_count; k++)
                s->points[k].pos = s->points[k].pos - removed + length;
            for (size_t k = 0; k < s->row_count; k++)
                s->rows[k].pos = s->rows[k].pos - removed + length;
            continue;
        }
        if (from >= s->start && to <= s->end && removed_newlines == 0 && added_newlines == 0) {
            /* Inside the line: what comes before the edit is still right -
             * but a checkpoint just before it may now be inside a longer
             * character (a broken one completed by the inserted bytes). */
            while (s->point_count > 0 && s->points[s->point_count - 1].pos + 4 > from)
                s->point_count--;
            /* A row's end depends on the text a little past it (the word
             * that did not fit): keep only rows well before the edit. */
            size_t reach = 4 * (size_t)(s->wrap_width > 0 ? s->wrap_width : 1) + 8;
            while (s->row_count > 0 && s->rows[s->row_count - 1].pos + reach > from)
                s->row_count--;
            s->wrap_total_known = false;
            s->end = s->end - removed + length;
            /* Removing text never widens a line; inserting widens it by
             * at most its own columns plus one tab stop (a tab after it
             * may jump to the next stop). */
            if (s->width_known && length > 0)
                s->width += columns_upper_bound(text, length, doc->tab_width) + doc->tab_width - 1;
            s->width_exact = false;
            continue;
        }
        slot_clear(s);                      /* lines joined or split */
    }
}
