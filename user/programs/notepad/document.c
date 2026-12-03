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
 * OUT OF MEMORY
 * doc_replace reserves the buffer space and builds the undo record BEFORE
 * changing anything; once both succeeded, nothing can fail. So an edit
 * either happens completely, with its undo step, or not at all.
 */
#include "notepad.h"

void doc_init(struct document *doc)
{
    memset(doc, 0, sizeof *doc);
    tb_init(&doc->text);
    doc->goal_column = -1;
    doc->eol = EOL_LF;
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
        doc->undo_bytes -= doc->records[i].removed_length + doc->records[i].inserted_length;
        free_record(&doc->records[i]);
    }
    if (doc->save_point > from)
        doc->save_point_lost = true;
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
        doc->undo_bytes -= doc->records[i].removed_length + doc->records[i].inserted_length;
        free_record(&doc->records[i]);
    }
    memmove(doc->records, doc->records + n, (doc->record_count - n) * sizeof *doc->records);
    doc->record_count -= n;
    doc->undo_position = doc->undo_position > n ? doc->undo_position - n : 0;
    if (doc->save_point < n)
        doc->save_point_lost = true;
    else
        doc->save_point -= n;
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
}

bool doc_modified(const struct document *doc)
{
    return doc->save_point_lost || doc->save_point != doc->undo_position;
}

bool doc_can_undo(const struct document *doc)
{
    return doc->undo_position > 0;
}

bool doc_can_redo(const struct document *doc)
{
    return doc->undo_position < doc->record_count;
}

/* Grow a record's text array to hold `need` bytes. */
static bool grow_text(char **text, size_t *capacity, size_t need)
{
    if (need <= *capacity)
        return true;
    size_t c = *capacity * 2 > need ? *capacity * 2 : need;
    if (c < 32)
        c = 32;
    char *p = np_realloc(*text, c);
    if (p == NULL)
        return false;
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
         * first, then "hello ". */
        if (r->inserted_length > 0 && length > 0 && !is_space(text[0]) && text[0] != '\n' &&
            is_space(r->inserted[r->inserted_length - 1]))
            return false;
        if (!grow_text(&r->inserted, &r->inserted_capacity, r->inserted_length + length))
            return false;
        memcpy(r->inserted + r->inserted_length, text, length);
        r->inserted_length += length;
        break;
    case UNDO_BACKSPACE:
        /* Eating backwards: the removed text goes IN FRONT. */
        if (length != 0 || r->inserted_length != 0 || to != r->pos)
            return false;
        if (!grow_text(&r->removed, &r->removed_capacity, r->removed_length + removed))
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
        if (!grow_text(&r->removed, &r->removed_capacity, r->removed_length + removed))
            return false;
        tb_copy(&doc->text, from, removed, r->removed + r->removed_length);
        r->removed_length += removed;
        break;
    default:
        return false;
    }
    doc->undo_bytes += removed + length;
    r->anchor_after = r->caret_after = from + length;
    return true;
}

/* Record an edit as a new undo step. 0 or -ENOMEM (nothing recorded). */
static int record_edit(struct document *doc, size_t from, size_t to, const char *text,
                       size_t length, enum undo_kind kind)
{
    if (merge_edit(doc, from, to, text, length, kind))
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
    if (length > 0) {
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
            free(r.inserted);
            return -ENOMEM;
        }
        doc->records = grown;
        doc->record_capacity = capacity;
    }
    drop_redo(doc, doc->undo_position);
    doc->records[doc->record_count++] = r;
    doc->undo_position = doc->record_count;
    doc->undo_bytes += removed + length;

    /* Over the limits: forget the oldest quarter at once (dropping one
     * at a time would move the whole array on every edit). The newest
     * step always stays, however big. */
    if (doc->record_count > UNDO_MAX_RECORDS || doc->undo_bytes > UNDO_MAX_BYTES) {
        size_t n = doc->record_count / 4 ? doc->record_count / 4 : 1;
        while (n < doc->record_count - 1 && doc->undo_bytes > UNDO_MAX_BYTES) {
            /* Bytes still too many after a quarter: drop more. */
            size_t bytes = 0;
            for (size_t i = 0; i < n; i++)
                bytes += doc->records[i].removed_length + doc->records[i].inserted_length;
            if (doc->undo_bytes - bytes <= UNDO_MAX_BYTES)
                break;
            n++;
        }
        if (n > doc->record_count - 1)
            n = doc->record_count - 1;
        drop_oldest(doc, n);
    }
    return 0;
}

/* ---------------------------------------------------------- the widest -- */

/* Columns of the text [start, end) of one line, starting at column col. */
static size_t columns_between(const struct document *doc, size_t start, size_t end, size_t col)
{
    size_t pos = start;
    while (pos < end) {
        size_t n;
        const char *p = tb_chunk(&doc->text, pos, &n);
        if (n == 0)
            break;
        if (n > end - pos)
            n = end - pos;
        /* Fast path: ASCII bytes are one character each. */
        size_t i = 0;
        while (i < n && (uint8_t)p[i] < 0x80) {
            col = p[i] == '\t' ? (col / TAB_WIDTH + 1) * TAB_WIDTH : col + 1;
            i++;
        }
        pos += i;
        if (i < n) {
            size_t size;
            tb_char(&doc->text, pos, &size);
            pos += size ? size : 1;
            col++;
        }
    }
    return col;
}

size_t doc_line_columns(const struct document *doc, size_t line)
{
    return columns_between(doc, tb_line_start(&doc->text, line), tb_line_end(&doc->text, line), 0);
}

void doc_recount_widest(struct document *doc)
{
    size_t widest = 0, lines = tb_lines(&doc->text);
    for (size_t line = 0; line < lines; line++) {
        size_t c = doc_line_columns(doc, line);
        if (c > widest)
            widest = c;
    }
    doc->widest = widest;
    doc->widest_stale = false;
}

/* ------------------------------------------------------------- editing -- */

/* Count '\n' in text. */
static size_t newlines_in(const char *text, size_t length)
{
    size_t n = 0;
    for (size_t i = 0; i < length; i++)
        n += text[i] == '\n';
    return n;
}

/*
 * Replace [from, to) by text without recording undo (used by doc_replace
 * and by undo/redo themselves). 0 or -ENOMEM with nothing changed.
 * Notes what changed, for the redraw.
 */
static int raw_replace(struct document *doc, size_t from, size_t to, const char *text,
                       size_t length)
{
    size_t added_lines = newlines_in(text, length);
    int err = tb_reserve(&doc->text, length, added_lines);
    if (err < 0)
        return err;
    doc->change_line = tb_line_of(&doc->text, from);
    doc->change_multiline = added_lines > 0 ||
                            (to > from && tb_line_of(&doc->text, to) != doc->change_line);
    tb_delete(&doc->text, from, to - from);
    if (tb_insert(&doc->text, from, text, length) < 0)
        return -ENOMEM;                 /* can't happen: reserved above */
    /* The widest line: new text can only widen the lines it lands on;
     * removed text may have narrowed the widest one - recount later. */
    for (size_t line = doc->change_line; line <= doc->change_line + added_lines; line++) {
        size_t c = doc_line_columns(doc, line);
        if (c > doc->widest)
            doc->widest = c;
    }
    if (to > from)
        doc->widest_stale = true;
    return 0;
}

int doc_replace(struct document *doc, size_t from, size_t to, const char *text, size_t length,
                enum undo_kind kind)
{
    size_t total = doc_length(doc);
    if (from > to) {
        size_t t = from;
        from = to;
        to = t;
    }
    if (to > total)
        to = total;
    if (from > to)
        from = to;
    if (doc->read_only)
        return -EROFS;
    if (from == to && length == 0)
        return 0;
    if (total - (to - from) + length > DOC_MAX_BYTES)
        return -EFBIG;
    /* Reserve first: once the record exists, the edit must not fail. */
    int err = tb_reserve(&doc->text, length, newlines_in(text, length));
    if (err == 0)
        err = record_edit(doc, from, to, text, length, kind);
    if (err < 0)
        return err;
    raw_replace(doc, from, to, text, length);   /* reserved: can't fail */
    doc->caret = doc->anchor = from + length;
    doc->goal_column = -1;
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
    doc->change_line = 0;
    doc->change_multiline = true;
    doc_recount_widest(doc);
}

uint64_t doc_file_size(const struct document *doc)
{
    uint64_t size = doc_length(doc);
    if (doc->eol == EOL_CRLF)
        size += tb_lines(&doc->text) - 1;   /* a '\r' before each '\n' */
    if (doc->bom)
        size += 3;
    return size;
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

size_t doc_column(const struct document *doc, size_t pos)
{
    size_t line = tb_line_of(&doc->text, pos);
    return columns_between(doc, tb_line_start(&doc->text, line), pos, 0);
}

size_t doc_pos_at_column(const struct document *doc, size_t line, size_t column, bool nearest)
{
    size_t pos = tb_line_start(&doc->text, line), end = tb_line_end(&doc->text, line);
    size_t col = 0;
    while (pos < end) {
        size_t size;
        uint32_t c = tb_char(&doc->text, pos, &size);
        if (size == 0)
            break;
        size_t next = c == '\t' ? (col / TAB_WIDTH + 1) * TAB_WIDTH : col + 1;
        if (next > column) {
            /* `column` falls inside this character: pick an edge. */
            if (nearest && next - column < column - col)
                return pos + size;
            return pos;
        }
        col = next;
        pos += size;
    }
    return end;
}

/* --------------------------------------------------------------- words -- */

enum char_class { CLASS_SPACE, CLASS_NEWLINE, CLASS_WORD, CLASS_PUNCT };

static enum char_class class_of(uint32_t c)
{
    if (c == '\n')
        return CLASS_NEWLINE;
    if (c == ' ' || c == '\t' || c == '\r' || c == 0xA0 || c == 0x3000)
        return CLASS_SPACE;
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        c == '_' || (c >= 0x80 && c != 0xFFFD))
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
