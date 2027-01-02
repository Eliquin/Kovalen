/*
 * document.c - a text buffer with a caret, a selection, and undo/redo:
 * everything the editor DOES to text, with no idea how it is drawn.
 *
 * THE SELECTION
 * Two offsets: the caret (where typing goes, and the end that moves with
 * Shift+arrows) and the anchor (the end that stays put). Equal means no
 * selection. Every command that edits replaces the selection - typing
 * over selected text, Backspace on a selection - which is why there is
 * one editing primitive, doc_replace, and everything else calls it.
 *
 * UNDO
 * Each edit is recorded as "at pos, this text was replaced by that one",
 * plus where the selection was before and after. Undoing replaces the
 * new text by the old one again; redoing the other way round. Records
 * are kept in an array: [0, undo_position) can be undone, the rest
 * redone. A new edit after some undos throws the redo part away (the
 * usual linear undo).
 *
 * Typing a word letter by letter would make one undo step per letter,
 * which nobody wants. So small edits MERGE into the previous record while
 * they continue it: typed characters that follow each other, Backspaces
 * eating backwards, Deletes eating forwards. Moving the caret, clicking,
 * saving or a different kind of edit "seals" the record, and the next edit
 * starts a new one. Typing also starts a new step at the beginning of each
 * word, so Ctrl+Z takes back a sentence word by word.
 *
 * "MODIFIED"
 * Instead of a flag that would go wrong after undo, the document compares
 * the current undo position with the one at the last save: undoing back
 * to the saved state makes the document unmodified again, as in every
 * good editor. When the saved state can't be reached any more (its
 * records were trimmed, or thrown away with the redo part), the document
 * stays modified until the next save.
 *
 * Undo has no limit on the number of steps, only on memory (UNDO_MAX_BYTES,
 * the steps' text plus their bookkeeping): past it, the oldest steps go.
 * A big operation - replace all, changing every line ending - is ONE step
 * holding the replaced span, so it undoes in one go.
 *
 * OUT OF MEMORY
 * doc_replace reserves the buffer space and builds the undo record BEFORE
 * changing anything; once both succeeded, nothing can fail. So an edit
 * either happens completely, with its undo step, or not at all.
 */
#include "notepad.h"

size_t doc_max_bytes = DOC_MAX_BYTES;
size_t undo_max_bytes = UNDO_MAX_BYTES;

void doc_init(struct document *doc)
{
    memset(doc, 0, sizeof *doc);
    tb_init(&doc->text);
    doc->goal_column = -1;
    doc->eol = EOL_LF;
    doc->tab_width = TAB_WIDTH_DEFAULT;
}

/* What a record costs besides its text: the array entry and the two
 * allocations' headers. Counted so a million one-letter steps can't use
 * unbounded memory either. */
#define RECORD_OVERHEAD (sizeof(struct undo_record) + 96)

static size_t record_bytes(const struct undo_record *r)
{
    return r->removed_capacity + r->inserted_capacity + RECORD_OVERHEAD;
}

/* ------------------------------------------------------------------ undo -- */

static void free_record(struct undo_record *r)
{
    free(r->removed);
    free(r->inserted);
    memset(r, 0, sizeof *r);
}

/* Throw away records[from..record_count) (the redo part). */
static void drop_redo(struct document *doc, size_t from)
{
    for (size_t i = from; i < doc->record_count; i++) {
        doc->undo_bytes -= record_bytes(&doc->records[i]);
        free_record(&doc->records[i]);
    }
    if (doc->save_point > from)
        doc->save_point_lost = true;
    if (doc->written_point > from)
        doc->written_lost = true;
    doc->record_count = from;
    if (doc->undo_position > from)
        doc->undo_position = from;
}

/* Forget the oldest `n` records (to stay within the undo limits). */
static void drop_oldest(struct document *doc, size_t n)
{
    if (n > doc->record_count)
        n = doc->record_count;
    for (size_t i = 0; i < n; i++) {
        doc->undo_bytes -= record_bytes(&doc->records[i]);
        free_record(&doc->records[i]);
    }
    memmove(doc->records, doc->records + n, (doc->record_count - n) * sizeof *doc->records);
    doc->record_count -= n;
    doc->undo_position = doc->undo_position > n ? doc->undo_position - n : 0;
    if (doc->save_point < n)
        doc->save_point_lost = true;
    else
        doc->save_point -= n;
    if (doc->written_point < n)
        doc->written_lost = true;
    else
        doc->written_point -= n;
}

void doc_clear_undo(struct document *doc)
{
    bool was_modified = doc_modified(doc);
    for (size_t i = 0; i < doc->record_count; i++)
        free_record(&doc->records[i]);
    free(doc->records);
    doc->records = NULL;
    doc->record_count = doc->record_capacity = doc->undo_position = 0;
    doc->undo_bytes = 0;
    doc->save_point = 0;
    doc->save_point_lost = was_modified;
    doc->written_point = 0;
    doc->written_lost = true;           /* that text can't be reached now */
}

void doc_seal(struct document *doc)
{
    if (doc->undo_position > 0)
        doc->records[doc->undo_position - 1].sealed = true;
}

void doc_mark_saved(struct document *doc)
{
    doc_seal(doc);                      /* later typing must not join a saved step */
    doc->save_point = doc->undo_position;
    doc->save_point_lost = false;
    doc->format_changed = false;
}

/* The text as it is now is being written for a save that completes
 * later (doc_mark_saved_written). */
void doc_mark_written(struct document *doc)
{
    doc_seal(doc);
    doc->written_point = doc->undo_position;
    doc->written_lost = false;
    doc->written_eol = doc->eol;
    doc->written_encoding = doc->encoding;
    doc->written_no_bom = doc->no_bom;
}

/* That save completed: the file holds the text as it was when written,
 * so the document is unmodified only if it is still there. */
void doc_mark_saved_written(struct document *doc)
{
    if (doc->written_lost) {
        doc->save_point_lost = true;
        return;
    }
    doc->save_point = doc->written_point;
    doc->save_point_lost = false;
    doc->format_changed = doc->eol != doc->written_eol ||
                          doc->encoding != doc->written_encoding ||
                          doc->no_bom != doc->written_no_bom;
}

bool doc_modified(const struct document *doc)
{
    return doc->save_point_lost || doc->format_changed || doc->save_point != doc->undo_position;
}

bool doc_can_undo(const struct document *doc)
{
    return doc->undo_position > 0;
}

bool doc_can_redo(const struct document *doc)
{
    return doc->undo_position < doc->record_count;
}

/* Grow a record's text array to hold `need` bytes (the growth counted in
 * the document's undo memory). */
static bool grow_text(struct document *doc, char **text, size_t *capacity, size_t need)
{
    if (need <= *capacity)
        return true;
    size_t c = *capacity * 2 > need ? *capacity * 2 : need;
    if (c < 32)
        c = 32;
    char *p = np_realloc(*text, c);
    if (p == NULL)
        return false;
    doc->undo_bytes += c - *capacity;
    *text = p;
    *capacity = c;
    return true;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t';
}

/*
 * Try to make this edit part of the last undo step. Only the three
 * "small edit" kinds merge, only at the very end of the history, only
 * into an unsealed record of the same kind that this edit continues.
 */
static bool merge_edit(struct document *doc, size_t from, size_t to, const char *text,
                       size_t length, enum undo_kind kind)
{
    if (kind == UNDO_OTHER || doc->undo_position == 0 ||
        doc->undo_position != doc->record_count)
        return false;
    struct undo_record *r = &doc->records[doc->undo_position - 1];
    if (r->sealed || r->kind != kind)
        return false;
    size_t removed = to - from;
    switch (kind) {
    case UNDO_TYPING:
        if (removed != 0 || from != r->pos + r->inserted_length)
            return false;
        /* A new word starts a new step: "hello world" undoes "world"
         * first, then "hello "; so does a new line. */
        if (r->inserted_length > 0 && length > 0 && !is_space(text[0]) && text[0] != '\n' &&
            (is_space(r->inserted[r->inserted_length - 1]) ||
             r->inserted[r->inserted_length - 1] == '\n'))
            return false;
        if (!grow_text(doc, &r->inserted, &r->inserted_capacity, r->inserted_length + length))
            return false;
        memcpy(r->inserted + r->inserted_length, text, length);
        r->inserted_length += length;
        break;
    case UNDO_BACKSPACE:
        /* Eating backwards: the removed text goes IN FRONT. */
        if (length != 0 || r->inserted_length != 0 || to != r->pos)
            return false;
        if (!grow_text(doc, &r->removed, &r->removed_capacity, r->removed_length + removed))
            return false;
        memmove(r->removed + removed, r->removed, r->removed_length);
        tb_copy(&doc->text, from, removed, r->removed);
        r->removed_length += removed;
        r->pos = from;
        break;
    case UNDO_DELETE:
        /* Eating forwards: the caret stays, the text goes AFTER. */
        if (length != 0 || r->inserted_length != 0 || from != r->pos)
            return false;
        if (!grow_text(doc, &r->removed, &r->removed_capacity, r->removed_length + removed))
            return false;
        tb_copy(&doc->text, from, removed, r->removed + r->removed_length);
        r->removed_length += removed;
        break;
    default:
        return false;
    }
    r->anchor_after = r->caret_after = from + length;
    return true;
}

/* Keep the undo memory within undo_max_bytes: forget the oldest steps,
 * at least a quarter of them at once (dropping one at a time would move
 * the whole array on every edit). The newest step always stays. */
static void trim_undo(struct document *doc)
{
    if (doc->undo_bytes <= undo_max_bytes || doc->record_count < 2)
        return;
    size_t n = 0, freed = 0;
    while (n < doc->record_count - 1 &&
           (n < doc->record_count / 4 || doc->undo_bytes - freed > undo_max_bytes)) {
        freed += record_bytes(&doc->records[n]);
        n++;
    }
    drop_oldest(doc, n);
}

/*
 * Record an edit as a new undo step. 0 or -ENOMEM (nothing recorded).
 * `owned`: the inserted text is a block the record takes over (big
 * edits built by the caller), instead of a copy of `text`.
 */
static int record_edit(struct document *doc, size_t from, size_t to, const char *text,
                       size_t length, enum undo_kind kind, char *owned)
{
    if (owned == NULL && merge_edit(doc, from, to, text, length, kind))
        return 0;

    size_t removed = to - from;
    struct undo_record r;
    memset(&r, 0, sizeof r);
    r.pos = from;
    r.kind = kind;
    r.anchor_before = doc->anchor;
    r.caret_before = doc->caret;
    r.anchor_after = r.caret_after = from + length;
    if (removed > 0) {
        r.removed = np_malloc(removed);
        if (r.removed == NULL)
            return -ENOMEM;
        tb_copy(&doc->text, from, removed, r.removed);
        r.removed_length = r.removed_capacity = removed;
    }
    if (owned != NULL) {
        r.inserted = owned;
        r.inserted_length = r.inserted_capacity = length;
    } else if (length > 0) {
        /* Typing gets room to grow; other edits are exact. */
        size_t capacity = kind == UNDO_TYPING && length < 32 ? 32 : length;
        r.inserted = np_malloc(capacity);
        if (r.inserted == NULL) {
            free(r.removed);
            return -ENOMEM;
        }
        memcpy(r.inserted, text, length);
        r.inserted_length = length;
        r.inserted_capacity = capacity;
    }
    /* Room in the array: the redo part is about to go, so count without
     * it - but only drop it once nothing can fail any more. */
    if (doc->undo_position >= doc->record_capacity) {
        size_t capacity = doc->record_capacity ? doc->record_capacity * 2 : 64;
        struct undo_record *grown = np_realloc(doc->records, capacity * sizeof *grown);
        if (grown == NULL) {
            free(r.removed);
            if (owned == NULL)
                free(r.inserted);
            return -ENOMEM;
        }
        doc->records = grown;
        doc->record_capacity = capacity;
    }
    drop_redo(doc, doc->undo_position);
    doc->records[doc->record_count++] = r;
    doc->undo_position = doc->record_count;
    doc->undo_bytes += record_bytes(&r);
    trim_undo(doc);
    return 0;
}

/* ------------------------------------------------------------- editing -- */

/*
 * Replace [from, to) by text without recording undo (used by doc_replace
 * and by undo/redo themselves). 0 or -ENOMEM with nothing changed.
 * Notes what changed, for the redraw, and keeps the column cache and the
 * widest line up to date.
 */
static int raw_replace(struct document *doc, size_t from, size_t to, const char *text,
                       size_t length)
{
    size_t added_lines = np_count_byte(text, length, '\n');
    int err = tb_reserve(&doc->text, length, added_lines);
    if (err < 0)
        return err;
    size_t removed_lines = 0;
    doc->change_line = tb_line_of(&doc->text, from);
    if (to > from)
        removed_lines = tb_line_of(&doc->text, to) - doc->change_line;
    doc->change_multiline = added_lines > 0 || removed_lines > 0;
    columns_edit(doc, from, to - from, text, length, removed_lines, added_lines);
    tb_delete(&doc->text, from, to - from);
    if (tb_insert(&doc->text, from, text, length) < 0)
        return -ENOMEM;                 /* can't happen: reserved above */
    doc->generation++;
    /* A running recount of the widest line goes on from the same line. */
    if (doc->widest_stale && doc->change_line < doc->widest_scan_line) {
        size_t line = doc->widest_scan_line + added_lines;
        line = line > removed_lines ? line - removed_lines : 0;
        doc->widest_scan_line = line > doc->change_line ? line : doc->change_line;
    }
    /* The widest line: new text can only widen the lines it lands on;
     * removed text may have narrowed the widest one - recount later. A
     * recount already running keeps the maximum of the lines it has
     * passed, so a change there that may narrow one starts it over. */
    bool recount = to > from;
    for (size_t line = doc->change_line; line <= doc->change_line + added_lines; line++) {
        bool exact;
        size_t c = doc_line_columns_bound(doc, line, &exact);
        if (c > doc->widest)
            doc->widest = c;
        if (!exact)
            recount = true;
        else if (doc->widest_stale && line < doc->widest_scan_line && c > doc->widest_scan_max)
            doc->widest_scan_max = c;
    }
    if (recount) {
        if (!doc->widest_stale || doc->change_line < doc->widest_scan_line) {
            doc->widest_scan_line = 0;
            doc->widest_scan_max = 0;
        }
        doc->widest_stale = true;
    }
    return 0;
}

/* Clamp and order [from, to); the checks every edit shares. */
static int check_edit(struct document *doc, size_t *from, size_t *to, size_t length)
{
    size_t total = doc_length(doc);
    if (*from > *to) {
        size_t t = *from;
        *from = *to;
        *to = t;
    }
    if (*to > total)
        *to = total;
    if (*from > *to)
        *from = *to;
    if (doc->read_only)
        return -EROFS;
    if (length > doc_max_bytes || total - (*to - *from) > doc_max_bytes - length)
        return -EFBIG;
    return 0;
}

int doc_replace(struct document *doc, size_t from, size_t to, const char *text, size_t length,
                enum undo_kind kind)
{
    int err = check_edit(doc, &from, &to, length);
    if (err < 0)
        return err;
    if (from == to && length == 0)
        return 0;
    /* Reserve first: once the record exists, the edit must not fail. */
    err = tb_reserve(&doc->text, length, np_count_byte(text, length, '\n'));
    if (err == 0)
        err = record_edit(doc, from, to, text, length, kind, NULL);
    if (err < 0)
        return err;
    raw_replace(doc, from, to, text, length);   /* reserved: can't fail */
    doc->caret = doc->anchor = from + length;
    doc->goal_column = -1;
    return 0;
}

int doc_replace_owned(struct document *doc, size_t from, size_t to, char *text, size_t length)
{
    int err = check_edit(doc, &from, &to, length);
    if (err == 0 && from == to && length == 0) {
        free(text);
        return 0;
    }
    if (err == 0)
        err = tb_reserve(&doc->text, length, np_count_byte(text, length, '\n'));
    if (err == 0)
        err = record_edit(doc, from, to, text, length, UNDO_OTHER, text);
    if (err < 0) {
        free(text);
        return err;
    }
    raw_replace(doc, from, to, text, length);
    doc->caret = doc->anchor = from + length;
    doc->goal_column = -1;
    doc_seal(doc);
    return 0;
}

int doc_type(struct document *doc, const char *text, size_t length)
{
    return doc_replace(doc, doc_sel_start(doc), doc_sel_end(doc), text, length, UNDO_TYPING);
}

int doc_paste(struct document *doc, const char *text, size_t length)
{
    int err = doc_replace(doc, doc_sel_start(doc), doc_sel_end(doc), text, length, UNDO_OTHER);
    if (err == 0)
        doc_seal(doc);
    return err;
}

int doc_delete_selection(struct document *doc)
{
    if (!doc_has_selection(doc))
        return 0;
    return doc_replace(doc, doc_sel_start(doc), doc_sel_end(doc), "", 0, UNDO_OTHER);
}

int doc_newline(struct document *doc, bool auto_indent)
{
    if (!auto_indent)
        return doc_type(doc, "\n", 1);
    /* The blanks the caret's line starts with (only those before the
     * caret: Enter inside the indentation must not double it). */
    const struct text_buffer *tb = &doc->text;
    size_t start = tb_line_start(tb, tb_line_of(tb, doc_sel_start(doc)));
    size_t limit = doc_sel_start(doc), end = start;
    while (end < limit && (tb_byte(tb, end) == ' ' || tb_byte(tb, end) == '\t'))
        end++;
    if (end - start > 256)
        end = start + 256;              /* a sane limit for the copy */
    char text[260];
    text[0] = '\n';
    tb_copy(tb, start, end - start, text + 1);
    return doc_type(doc, text, end - start + 1);
}

void doc_selected_lines(const struct document *doc, size_t *from, size_t *to)
{
    const struct text_buffer *tb = &doc->text;
    size_t a = doc_sel_start(doc), b = doc_sel_end(doc);
    size_t first = tb_line_of(tb, a), last = tb_line_of(tb, b);
    /* A selection ending at the very start of a line does not take it. */
    if (last > first && b == tb_line_start(tb, last))
        last--;
    *from = tb_line_start(tb, first);
    *to = last + 1 < tb_lines(tb) ? tb_line_start(tb, last + 1) : doc_length(doc);
}

/*
 * Rebuild the selected lines with `change` applied to each, as one undo
 * step, and select them. change(line text, length, out) writes the new
 * line to out (room for length + TAB_WIDTH_MAX) and returns its length.
 */
static int change_lines(struct document *doc, size_t (*change)(const struct document *,
                        const char *, size_t, char *, bool), bool spaces)
{
    if (doc->read_only)
        return -EROFS;
    size_t from, to;
    doc_selected_lines(doc, &from, &to);
    size_t length = to - from;
    char *old = np_malloc(length + 1);
    if (old == NULL)
        return -ENOMEM;
    tb_copy(&doc->text, from, length, old);
    size_t lines = np_count_byte(old, length, '\n') + 1;
    if (lines > (SIZE_MAX - length) / (TAB_WIDTH_MAX + 1)) {
        free(old);
        return -EFBIG;
    }
    char *out = np_malloc(length + lines * TAB_WIDTH_MAX + 1);
    if (out == NULL) {
        free(old);
        return -ENOMEM;
    }
    size_t w = 0, i = 0;
    while (i < length) {
        const char *nl = np_find_byte(old + i, length - i, '\n');
        size_t n = nl != NULL ? (size_t)(nl - (old + i)) : length - i;
        w += change(doc, old + i, n, out + w, spaces);
        i += n;
        if (nl != NULL) {
            out[w++] = '\n';
            i++;
        }
    }
    bool same = w == length && memcmp(out, old, length) == 0;
    free(old);
    if (same) {
        free(out);
        return 0;                       /* nothing to unindent: no step */
    }
    int err = doc_replace_owned(doc, from, to, out, w);
    if (err == 0)
        doc_select(doc, from, from + w);
    return err;
}

static size_t indent_line(const struct document *doc, const char *line, size_t n, char *out,
                          bool spaces)
{
    size_t w = 0;
    if (n > 0) {                        /* empty lines stay empty */
        if (spaces)
            for (size_t k = 0; k < doc->tab_width; k++)
                out[w++] = ' ';
        else
            out[w++] = '\t';
    }
    memcpy(out + w, line, n);
    return w + n;
}

static size_t unindent_line(const struct document *doc, const char *line, size_t n, char *out,
                            bool spaces)
{
    (void)spaces;
    size_t skip = 0;
    if (n > 0 && line[0] == '\t')
        skip = 1;
    else
        while (skip < n && skip < doc->tab_width && line[skip] == ' ')
            skip++;
    memcpy(out, line + skip, n - skip);
    return n - skip;
}

int doc_indent(struct document *doc, bool spaces)
{
    return change_lines(doc, indent_line, spaces);
}

int doc_unindent(struct document *doc)
{
    return change_lines(doc, unindent_line, false);
}

int doc_set_line_ending(struct document *doc, enum line_ending eol)
{
    if (eol == doc->eol || eol == EOL_MIXED)
        return 0;
    if (doc->eol == EOL_MIXED) {
        /* The '\r's are in the text: every "\r\n" and lone '\r' becomes
         * '\n', between the first and the last '\r', in one step. The
         * selection keeps its place in the text. */
        size_t length = doc_length(doc), first = SIZE_MAX, last = 0;
        for (size_t pos = 0; pos < length;) {
            size_t n;
            const char *p = tb_chunk(&doc->text, pos, &n);
            const char *cr = np_find_byte(p, n, '\r');
            if (cr == NULL) {
                pos += n;
                continue;
            }
            size_t at = pos + (size_t)(cr - p);
            if (first == SIZE_MAX)
                first = at;
            last = at;
            pos = at + 1;
        }
        if (first != SIZE_MAX) {
            if (doc->read_only)
                return -EROFS;
            size_t to = last + 1 + (tb_byte(&doc->text, last + 1) == '\n');
            char *out = np_malloc(to - first);
            if (out == NULL)
                return -ENOMEM;
            size_t w = 0, caret = doc->caret, anchor = doc->anchor;
            for (size_t r = first; r < to; r++) {
                char c = tb_byte(&doc->text, r);
                if (c == '\r' && r + 1 < to && tb_byte(&doc->text, r + 1) == '\n') {
                    if (caret > r) caret--;
                    if (anchor > r) anchor--;
                    continue;
                }
                out[w++] = c == '\r' ? '\n' : c;
            }
            int err = doc_replace_owned(doc, first, to, out, w);
            if (err < 0)
                return err;
            doc_select(doc, anchor, caret);
        }
    }
    doc->eol = eol;
    doc->format_changed = true;
    return 0;
}

void doc_set_encoding(struct document *doc, enum text_encoding encoding)
{
    if ((unsigned)encoding < ENC_COUNT && (doc->encoding != encoding || doc->no_bom)) {
        doc->encoding = encoding;
        doc->no_bom = false;            /* chosen: written the usual way */
        doc->format_changed = true;
    }
}

void doc_encode_problem(const struct document *doc, char *out, size_t size)
{
    size_t at = doc->encode_bad < doc_length(doc) ? (size_t)doc->encode_bad : 0;
    char bytes[8] = { 0 };
    size_t n = 0;
    for (; n < 4 && at + n < doc_length(doc); n++)
        bytes[n] = (char)tb_byte(&doc->text, at + n);
    size_t one;
    uint32_t c = utf8_decode(bytes, n, &one);
    char line[32];
    snprintf(line, sizeof line, "%lu", (unsigned long)tb_line_of(&doc->text, at) + 1);
    if (c == 0xFFFD && one == 1 && n > 0 && (uint8_t)bytes[0] >= 0x80)
        snprintf(out, size, "line %s has a byte that isn't text (%02X)", line,
                 (unsigned)(uint8_t)bytes[0]);
    else if (c < 0x20 || one == 0)
        snprintf(out, size, "line %s has a character it can't hold (U+%04lX)", line,
                 (unsigned long)c);
    else
        snprintf(out, size, "line %s has \u201C%.*s\u201D (U+%04lX), which it can't hold",
                 line, (int)one, bytes, (unsigned long)c);
}

int doc_backspace(struct document *doc)
{
    if (doc_has_selection(doc))
        return doc_delete_selection(doc);
    if (doc->caret == 0)
        return 0;
    return doc_replace(doc, doc_prev_char(doc, doc->caret), doc->caret, "", 0, UNDO_BACKSPACE);
}

int doc_delete_forward(struct document *doc)
{
    if (doc_has_selection(doc))
        return doc_delete_selection(doc);
    if (doc->caret >= doc_length(doc))
        return 0;
    int err = doc_replace(doc, doc->caret, doc_next_char(doc, doc->caret), "", 0, UNDO_DELETE);
    return err;
}

char *doc_copy_selection(const struct document *doc, size_t *length)
{
    size_t n = doc_sel_end(doc) - doc_sel_start(doc);
    *length = 0;
    if (n == 0)
        return NULL;
    char *copy = np_malloc(n);
    if (copy == NULL) {
        *length = SIZE_MAX;
        return NULL;
    }
    tb_copy(&doc->text, doc_sel_start(doc), n, copy);
    *length = n;
    return copy;
}

int doc_undo(struct document *doc)
{
    if (!doc_can_undo(doc))
        return 1;
    struct undo_record *r = &doc->records[doc->undo_position - 1];
    int err = raw_replace(doc, r->pos, r->pos + r->inserted_length, r->removed, r->removed_length);
    if (err < 0)
        return err;
    r->sealed = true;
    doc->undo_position--;
    doc->anchor = r->anchor_before;
    doc->caret = r->caret_before;
    doc->goal_column = -1;
    return 0;
}

int doc_redo(struct document *doc)
{
    if (!doc_can_redo(doc))
        return 1;
    struct undo_record *r = &doc->records[doc->undo_position];
    int err = raw_replace(doc, r->pos, r->pos + r->removed_length, r->inserted, r->inserted_length);
    if (err < 0)
        return err;
    r->sealed = true;
    doc->undo_position++;
    doc->anchor = r->anchor_after;
    doc->caret = r->caret_after;
    doc->goal_column = -1;
    return 0;
}

/* ------------------------------------------------------- the whole text -- */

void doc_free(struct document *doc)
{
    doc_clear_undo(doc);
    tb_free(&doc->text);
    columns_free(doc);
    doc_init(doc);
}

void doc_replace_text(struct document *doc, struct text_buffer *text)
{
    doc_clear_undo(doc);
    tb_free(&doc->text);
    doc->text = *text;
    tb_init(text);
    doc->caret = doc->anchor = 0;
    doc->goal_column = -1;
    doc->save_point = 0;
    doc->save_point_lost = false;
    doc->format_changed = false;
    /* Audit 18 L7: what the old text's file said about itself is not the
     * new text's. A loader sets these again from its own file. */
    doc->read_only = false;
    doc->binary = false;
    doc->file_read_only = false;
    doc->encode_bad = 0;
    doc->change_line = 0;
    doc->change_multiline = true;
    doc->generation++;
    columns_reset(doc);
    /* The widest line is counted while the user looks at the text, not
     * before it is shown: for a big file that is most of the loading. */
    doc->widest = 0;
    doc->widest_stale = true;
    doc->widest_scan_line = 0;
    doc->widest_scan_max = 0;
    doc_recount_widest_step(doc, 256 * 1024);
}

uint64_t doc_file_size(const struct document *doc)
{
    uint64_t size = doc_length(doc);
    if (doc->encoding != ENC_UTF8 && doc->encoding != ENC_UTF8_BOM) {
        /* Count the characters' bytes in that encoding, piece by piece
         * (encoding_size takes pieces cut anywhere). */
        size = 0;
        for (size_t pos = 0, n; pos < doc_length(doc); pos += n) {
            const char *p = tb_chunk(&doc->text, pos, &n);
            if (n == 0)
                break;
            size += encoding_size(doc->encoding, p, n);
        }
    }
    uint64_t unit = doc->encoding == ENC_UTF16LE || doc->encoding == ENC_UTF16BE ? 2 : 1;
    if (doc->eol == EOL_CRLF)         /* (a CR file: one '\r' per '\n') */
        size += unit * (tb_lines(&doc->text) - 1);  /* a '\r' before each '\n' */
    uint8_t bom[3];
    return size + (doc->no_bom ? 0 : encoding_bom(doc->encoding, bom));
}

const char *path_base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

const char *doc_name(const struct document *doc)
{
    if (doc->path[0] == '\0')
        return "Untitled";
    const char *name = path_base_name(doc->path);
    return name[0] != '\0' ? name : doc->path;
}

/* ------------------------------------------------- characters, columns -- */

size_t doc_next_char(const struct document *doc, size_t pos)
{
    size_t size;
    tb_char(&doc->text, pos, &size);
    return pos + size;
}

/*
 * The character before pos. UTF-8 makes this possible without scanning
 * from the start: continuation bytes look like 10xxxxxx, so step back over
 * at most three of them to a lead byte - then check that the character
 * starting there really ends at pos (in broken text it may not, and then
 * the byte just before pos is a character of its own, as the decoder
 * would see it going forwards).
 */
size_t doc_prev_char(const struct document *doc, size_t pos)
{
    if (pos == 0)
        return 0;
    for (size_t k = 1; k <= 4 && k <= pos; k++) {
        uint8_t b = (uint8_t)tb_byte(&doc->text, pos - k);
        if ((b & 0xC0) != 0x80) {
            size_t size;
            tb_char(&doc->text, pos - k, &size);
            return size == k ? pos - k : pos - 1;
        }
    }
    return pos - 1;
}

/* --------------------------------------------------------------- words -- */

enum char_class { CLASS_SPACE, CLASS_NEWLINE, CLASS_WORD, CLASS_PUNCT };

bool doc_is_word_char(uint32_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '_' || (c >= 0x80 && c != 0xFFFD && c != 0xA0 && c != 0x3000);
}

static enum char_class class_of(uint32_t c)
{
    if (c == '\n')
        return CLASS_NEWLINE;
    if (c == ' ' || c == '\t' || c == '\r' || c == 0xA0 || c == 0x3000)
        return CLASS_SPACE;
    if (doc_is_word_char(c))
        return CLASS_WORD;                  /* letters of every language */
    return CLASS_PUNCT;
}

static enum char_class class_at(const struct document *doc, size_t pos)
{
    size_t size;
    return class_of(tb_char(&doc->text, pos, &size));
}

size_t doc_word_right(const struct document *doc, size_t pos)
{
    size_t length = doc_length(doc);
    if (pos >= length)
        return length;
    enum char_class k = class_at(doc, pos);
    if (k == CLASS_NEWLINE)
        return pos + 1;                     /* to the start of the next line */
    if (k != CLASS_SPACE)
        while (pos < length && class_at(doc, pos) == k)
            pos = doc_next_char(doc, pos);
    while (pos < length && class_at(doc, pos) == CLASS_SPACE)
        pos = doc_next_char(doc, pos);
    return pos;
}

size_t doc_word_left(const struct document *doc, size_t pos)
{
    size_t start = pos;
    while (pos > 0 && class_at(doc, doc_prev_char(doc, pos)) == CLASS_SPACE)
        pos = doc_prev_char(doc, pos);
    if (pos == 0)
        return 0;
    size_t prev = doc_prev_char(doc, pos);
    enum char_class k = class_at(doc, prev);
    if (k == CLASS_NEWLINE)
        return pos == start ? prev : pos;   /* to the end of the line above */
    while (pos > 0 && class_at(doc, doc_prev_char(doc, pos)) == k)
        pos = doc_prev_char(doc, pos);
    return pos;
}

void doc_word_at(const struct document *doc, size_t pos, size_t *from, size_t *to)
{
    size_t length = doc_length(doc);
    *from = *to = pos;
    /* At a line's end (or the text's), use the character before. */
    if ((pos >= length || class_at(doc, pos) == CLASS_NEWLINE) && pos > 0 &&
        class_at(doc, doc_prev_char(doc, pos)) != CLASS_NEWLINE)
        pos = doc_prev_char(doc, pos);
    if (pos >= length)
        return;
    enum char_class k = class_at(doc, pos);
    if (k == CLASS_NEWLINE)
        return;
    size_t a = pos, b = pos;
    while (a > 0 && class_at(doc, doc_prev_char(doc, a)) == k)
        a = doc_prev_char(doc, a);
    while (b < length && class_at(doc, b) == k)
        b = doc_next_char(doc, b);
    *from = a;
    *to = b;
}

/* -------------------------------------------------------------- moving -- */

void doc_move(struct document *doc, size_t pos, bool extend, bool keep_goal)
{
    size_t length = doc_length(doc);
    if (pos > length)
        pos = length;
    doc->caret = pos;
    if (!extend)
        doc->anchor = pos;
    if (!keep_goal)
        doc->goal_column = -1;
    doc_seal(doc);
}

void doc_select(struct document *doc, size_t anchor, size_t caret)
{
    size_t length = doc_length(doc);
    doc->anchor = anchor > length ? length : anchor;
    doc->caret = caret > length ? length : caret;
    doc->goal_column = -1;
    doc_seal(doc);
}

size_t doc_smart_home(const struct document *doc)
{
    const struct text_buffer *tb = &doc->text;
    size_t line = tb_line_of(tb, doc->caret);
    size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line), p = start;
    while (p < end && (tb_byte(tb, p) == ' ' || tb_byte(tb, p) == '\t'))
        p++;
    return doc->caret == p ? start : p;
}

size_t doc_vertical(struct document *doc, int64_t lines)
{
    size_t line = tb_line_of(&doc->text, doc->caret);
    if (doc->goal_column < 0)
        doc->goal_column = (int64_t)doc_column(doc, doc->caret);
    int64_t target = (int64_t)line + lines;
    int64_t last = (int64_t)tb_lines(&doc->text) - 1;
    if (target < 0)
        target = 0;
    if (target > last)
        target = last;
    return doc_pos_at_column(doc, (size_t)target, (size_t)doc->goal_column, false);
}
