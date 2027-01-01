/*
 * edit.c - text in Kovalen UI: the text box, password box, text area and
 * spin box (kui.h "TK2c"; the look is DEFAULT_LOOK batches 1, 5, 6).
 *
 * WHO OWNS THE TEXT. The program does: it passes its text each frame (the
 * control's label) and gets a message with the new text after every edit
 * (kui_msg.text). The toolkit keeps, per element, what a program shouldn't
 * have to: the caret, the selection, the scroll, and its own copy of the
 * text while edits are on their way. Between an edit and the program's
 * next frame the program's text is out of date; so the toolkit counts the
 * edit messages not yet taken (`pending`) and keeps its copy until they
 * are - typing faster than the program draws loses nothing. Once every
 * message is taken, a text the program gives that differs is the
 * program's decision (it cleared the box, or refused a character) and
 * replaces the copy.
 *
 * The editing rules are look/edit.c's (the shared line editor of today's
 * apps, PLAN.md K264): the caret moves by characters (UTF-8), Shift
 * selects, typing replaces the selection, Ctrl+A/C/X/V, Backspace and
 * Delete. They are written again here because the toolkit is built for
 * the host and musl too, where look/edit.c's system calls don't exist;
 * the clipboard is the platform's (struct kui_clipboard).
 *
 * A PASSWORD is the system's (TOOLKIT.md section 9): drawn as dots, shown
 * only while its eye is held, never copied or cut, never in the meaning
 * tree, never typed by an agent (kui_act_text refuses), and its bytes are
 * wiped whenever they are given up (shrinking, growing, freeing).
 */
#include "kui/internal.h"
#include "gfx/font.h"

#define FIELD_MAX_DEFAULT  4096u
#define AREA_MAX_DEFAULT   65536u
#define DOT_POINTS         10           /* a password's dot per character     */
#define SPIN_TEXT          24

bool kui__is_text(uint8_t kind)
{
    return kind == KUI_FIELD || kind == KUI_PASSWORD || kind == KUI_TEXTAREA ||
           kind == KUI_SPINBOX;
}

static bool multiline(uint8_t kind)
{
    return kind == KUI_TEXTAREA;
}

static uint32_t max_of(const struct kui_node *n)
{
    uint32_t limit = n->p.max_length;
    if (n->kind == KUI_SPINBOX)
        return SPIN_TEXT;
    if (limit == 0)
        limit = multiline(n->kind) ? AREA_MAX_DEFAULT : FIELD_MAX_DEFAULT;
    return limit > KUI_TEXT_MAX ? KUI_TEXT_MAX : limit;
}

/* ------------------------------------------------------------ storage -- */

void kui__edit_free(struct kui_edit *e)
{
    if (e == NULL)
        return;
    if (e->text != NULL) {
        volatile char *wipe = e->text;      /* not optimised away */
        for (uint32_t i = 0; i < e->cap; i++)
            wipe[i] = 0;
        free(e->text);
    }
    free(e);
}

/* Room for `need` bytes and a NUL; the old block is wiped (a password's
 * characters must not stay behind in freed memory). */
static bool reserve(struct kui_edit *e, uint32_t need)
{
    if (need + 1 <= e->cap)
        return true;
    uint32_t cap = e->cap ? e->cap : 32;
    while (cap < need + 1)
        cap *= 2;
    char *grown = malloc(cap);
    if (grown == NULL)
        return false;
    memset(grown, 0, cap);
    if (e->text != NULL) {
        memcpy(grown, e->text, e->len);
        volatile char *wipe = e->text;
        for (uint32_t i = 0; i < e->cap; i++)
            wipe[i] = 0;
        free(e->text);
    }
    e->text = grown;
    e->cap = cap;
    return true;
}

/* Replace the text with `text` (at most `limit` bytes, cut at a character's
 * start), the caret at its end. False if there was no memory. */
static bool set_text(struct kui_edit *e, const char *text, size_t length, uint32_t limit)
{
    if (length > limit) {
        length = limit;
        while (length > 0 && ((uint8_t)text[length] & 0xC0) == 0x80)
            length--;
    }
    if (!reserve(e, (uint32_t)length))
        return false;
    if (length > 0)
        memmove(e->text, text, length);
    memset(e->text + length, 0, e->cap - length);     /* nothing left behind */
    e->len = (uint32_t)length;
    e->caret = e->anchor = e->len;
    return true;
}

/* The edit state of text control i, made when first needed (NULL: no
 * memory; the control then shows the program's text and takes no keys). */
struct kui_edit *kui__edit_of(struct kui_ui *ui, int32_t i)
{
    struct kui_record *r = kui__record(ui, &ui->nodes[i]);
    if (r->edit == NULL) {
        r->edit = calloc(1, sizeof *r->edit);
        if (r->edit == NULL)
            kui__fail(ui, -ENOMEM);
    }
    return r->edit;
}

static const struct kui_edit *edit_at(const struct kui_ui *ui, int32_t i)
{
    return ui->records.slots[ui->nodes[i].record].edit;
}

static bool is_time(const struct kui_node *n)
{
    return n->kind == KUI_SPINBOX && n->p.variant == KUI_SPIN_TIME;
}

static int64_t spin_clamp(const struct kui_node *n, int64_t v)
{
    int64_t lo = n->p.min < n->p.max ? n->p.min : n->p.max;
    int64_t hi = n->p.min < n->p.max ? n->p.max : n->p.min;
    if (is_time(n) && n->p.min == 0 && n->p.max == 0)
        hi = 24 * 60 - 1;                   /* a time: 00:00 to 23:59 */
    return v < lo ? lo : v > hi ? hi : v;
}

/* A spin box's value as it shows: a number, or a time "HH:MM" (minutes
 * after midnight; kept to a day). */
static void format_value(const struct kui_node *n, char *out, size_t size, int32_t value)
{
    if (is_time(n)) {
        int64_t v = value < 0 ? 0 : value > 24 * 60 - 1 ? 24 * 60 - 1 : value;
        snprintf(out, size, "%02d:%02d", (int)(v / 60), (int)(v % 60));
        return;
    }
    snprintf(out, size, "%d", (int)value);
}

/* Choose from `anchor` to `caret` of e's text (either way round), kept
 * to it and to whole characters: a range grows to the letters it
 * touches; a bare caret inside a letter goes back to its start. */
void kui__edit_choose(struct kui_edit *e, uint32_t anchor, uint32_t caret)
{
    if (anchor > e->len)
        anchor = e->len;
    if (caret > e->len)
        caret = e->len;
    bool bare = anchor == caret;
    uint32_t *low = anchor <= caret ? &anchor : &caret;
    uint32_t *high = anchor <= caret ? &caret : &anchor;
    while (*low > 0 && *low < e->len && ((uint8_t)e->text[*low] & 0xC0) == 0x80)
        (*low)--;
    if (bare) {
        *high = *low;
    } else {
        while (*high < e->len && ((uint8_t)e->text[*high] & 0xC0) == 0x80)
            (*high)++;
    }
    e->anchor = anchor;
    e->caret = caret;
    e->goal_x = -1;
}

/* 1.1 (TK7): the program puts a text control's selection (kui.h): now
 * if it is drawn and its text is in, else at the next kui_end. */
int kui_text_select(kui_ui *ui, kui_id id, size_t anchor, size_t caret)
{
    if (ui == NULL || id == 0)
        return -EINVAL;
    uint32_t a = anchor > UINT32_MAX ? UINT32_MAX : (uint32_t)anchor;
    uint32_t k = caret > UINT32_MAX ? UINT32_MAX : (uint32_t)caret;
    int32_t i = ui->building ? KUI_NONE : kui__node_of(ui, id);
    if (i != KUI_NONE && !kui__is_text(ui->nodes[i].kind))
        return -ENOSYS;
    if (i != KUI_NONE && ui->ended) {
        struct kui_edit *e = kui__edit_of(ui, i);
        if (e == NULL)
            return -ENOMEM;
        if (e->text != NULL && e->pending == 0 && !e->dirty) {
            kui__edit_choose(e, a, k);
            kui__edit_scroll(ui);
            kui__changed(ui);               /* the box shows it now */
            return 0;
        }
    }
    /* not drawn yet (or its text not in): at the next kui_end */
    ui->select_id = id;
    ui->select_from = a;
    ui->select_to = k;
    return 0;
}

/* After a frame is described: take the program's text where it has the
 * last word (no edit message of ours still unread, nothing half-typed). */
void kui__edit_sync(struct kui_ui *ui)
{
    for (uint32_t i = 0; i < ui->node_count; i++) {
        struct kui_node *n = &ui->nodes[i];
        if (!kui__is_text(n->kind))
            continue;
        struct kui_edit *e = kui__edit_of(ui, (int32_t)i);
        if (e == NULL)
            continue;
        e->secret = n->kind == KUI_PASSWORD;
        if (e->pending > 0 || e->dirty)
            continue;
        char spin[SPIN_TEXT + 1];
        const char *text = kui__text(ui, n);
        size_t length = n->text_len;
        if (n->kind == KUI_SPINBOX) {
            format_value(n, spin, sizeof spin, n->p.value);
            text = spin;
            length = strlen(spin);
        }
        if (e->text != NULL && length == e->len && memcmp(e->text, text, length) == 0) {
            if (n->id == ui->select_id)
                kui__edit_choose(e, ui->select_from, ui->select_to);
            if (n->id == ui->select_id)
                ui->select_id = 0;
            continue;
        }
        uint32_t caret = e->caret, anchor = e->anchor;
        if (!set_text(e, text, length, max_of(n))) {
            kui__fail(ui, -ENOMEM);
            continue;
        }
        if (n->id == ui->select_id) {       /* 1.1: kui_text_select's choice */
            kui__edit_choose(e, ui->select_from, ui->select_to);
            ui->select_id = 0;
        } else if (n->id == ui->focus) {    /* keep the caret where it was */
            e->caret = caret < e->len ? caret : e->len;
            e->anchor = anchor < e->len ? anchor : e->len;
            while (e->caret > 0 && ((uint8_t)e->text[e->caret] & 0xC0) == 0x80)
                e->caret--;
            while (e->anchor > 0 && ((uint8_t)e->text[e->anchor] & 0xC0) == 0x80)
                e->anchor--;
        }
    }
    ui->select_id = 0;                  /* (not in this frame: nothing chosen) */
}

/* A message taken by the program: one fewer edit on its way. */
void kui__edit_taken(struct kui_ui *ui, kui_id element)
{
    int32_t i = kui__node_of(ui, element);
    if (i == KUI_NONE)
        return;
    struct kui_edit *e = ui->records.slots[ui->nodes[i].record].edit;
    if (e != NULL && e->pending > 0)
        e->pending--;
}

/* --------------------------------------------------------- measuring -- */

/* The editor part of text control c (its text's rectangle and font), or
 * KUI_NONE. */
static int32_t editor_of(const struct kui_ui *ui, int32_t c)
{
    for (int32_t i = c + 1; i < (int32_t)ui->node_count && ui->nodes[i].owner == c; i++)
        if (ui->nodes[i].kind == KUI_EDITOR)
            return i;
    return KUI_NONE;
}

static bool shown_as_dots(const struct kui_ui *ui, const struct kui_node *c,
                          const struct kui_edit *e)
{
    return e->secret && ui->reveal != c->id;
}

/* The start of the line holding `at`, and its end (multi-line). */
static uint32_t line_start(const struct kui_edit *e, uint32_t at)
{
    while (at > 0 && e->text[at - 1] != '\n')
        at--;
    return at;
}

static uint32_t line_end(const struct kui_edit *e, uint32_t at)
{
    while (at < e->len && e->text[at] != '\n')
        at++;
    return at;
}

static uint32_t line_number(const struct kui_edit *e, uint32_t at)
{
    uint32_t line = 0;
    for (uint32_t i = 0; i < at; i++)
        line += e->text[i] == '\n';
    return line;
}

/* Pixels from the start of its line to byte `at`. */
static int32_t x_of(const struct kui_ui *ui, const struct gfx_font *f, const struct kui_node *c,
                    const struct kui_edit *e, uint32_t at)
{
    uint32_t from = multiline(c->kind) ? line_start(e, at) : 0;
    if (shown_as_dots(ui, c, e)) {
        int32_t chars = 0;
        for (uint32_t i = from; i < at; i++)
            chars += ((uint8_t)e->text[i] & 0xC0) != 0x80;
        return chars * kui__px(ui, DOT_POINTS);
    }
    return gfx_text_width_n(f, e->text + from, at - from);
}

/* The byte nearest x pixels into the line starting at `from`. One walk
 * over the line (audit 15: measuring each offset from the line's start was
 * O(n^2), 0.4 s a click in a 20 KB line); the same boundaries and the same
 * tie rule (the earlier one) as x_of measures. */
static uint32_t at_x(const struct kui_ui *ui, const struct gfx_font *f, const struct kui_node *c,
                     const struct kui_edit *e, uint32_t from, int32_t x)
{
    uint32_t end = multiline(c->kind) ? line_end(e, from) : e->len;
    if (!shown_as_dots(ui, c, e))
        return from + (uint32_t)gfx_text_nearest(f, e->text + from, end - from, x);
    int32_t dot = kui__px(ui, DOT_POINTS);
    int64_t best_gap = x < 0 ? -(int64_t)x : x, width = 0;
    uint32_t best = from;
    for (uint32_t i = from; i < end;) {
        uint32_t next = i + 1;
        while (next < end && ((uint8_t)e->text[next] & 0xC0) == 0x80)
            next++;
        width += dot;
        int64_t gap = width - x;
        if (gap >= 0 && gap >= best_gap)
            break;
        gap = gap < 0 ? -gap : gap;
        if (gap < best_gap) {
            best_gap = gap;
            best = next;
        }
        i = next;
    }
    return best;
}

/* Keep each focused editor's caret in sight (and every scroll in range). */
void kui__edit_scroll(struct kui_ui *ui)
{
    for (uint32_t c = 0; c < ui->node_count; c++) {
        const struct kui_node *n = &ui->nodes[c];
        if (!kui__is_text(n->kind))
            continue;
        struct kui_edit *e = ui->records.slots[n->record].edit;
        int32_t ed = editor_of(ui, (int32_t)c);
        if (e == NULL || ed == KUI_NONE)
            continue;
        const struct kui_node *box = &ui->nodes[ed];
        const struct gfx_font *f = kui__font(ui, box);
        int32_t w = box->r.w, h = box->r.h, room = kui__px(ui, 2);
        int32_t cx = x_of(ui, f, n, e, e->caret);
        if (n->id == ui->focus) {
            if (cx - e->scroll_x > w - room)
                e->scroll_x = cx - w + room;
            if (cx < e->scroll_x)
                e->scroll_x = cx;
            if (multiline(n->kind)) {
                int32_t top = (int32_t)line_number(e, e->caret) * f->line_height;
                if (top + f->line_height - e->scroll_y > h)
                    e->scroll_y = top + f->line_height - h;
                if (top < e->scroll_y)
                    e->scroll_y = top;
            }
        }
        if (!multiline(n->kind)) {
            int32_t most = x_of(ui, f, n, e, e->len) - w + room;
            if (e->scroll_x > most)
                e->scroll_x = most;
            e->scroll_y = 0;
        } else {
            int32_t most = (int32_t)(line_number(e, e->len) + 1) * f->line_height - h;
            if (e->scroll_y > most)
                e->scroll_y = most;
            if (e->scroll_y < 0)
                e->scroll_y = 0;
        }
        if (e->scroll_x < 0)
            e->scroll_x = 0;
    }
}

/* -------------------------------------------------------------- edits -- */

static void post_text(struct kui_ui *ui, int32_t c, struct kui_edit *e, int64_t value,
                      enum kui_source source, uint32_t agent)
{
    const struct kui_node *n = &ui->nodes[c];
    if (n->p.msg == 0)
        return;
    struct kui_msg m = {
        .size = sizeof m, .msg = n->p.msg, .element = n->id, .source = source,
        .agent = source == KUI_SOURCE_AGENT ? agent : 0, .value = value,
        .text = e->text, .text_len = e->len,
        .modifiers = source == KUI_SOURCE_PERSON ? ui->key_mods : 0,
    };
    if (kui__post(ui, &m))
        e->pending++;
}

static uint32_t sel_lo(const struct kui_edit *e)
{
    return e->caret < e->anchor ? e->caret : e->anchor;
}

static uint32_t sel_hi(const struct kui_edit *e)
{
    return e->caret > e->anchor ? e->caret : e->anchor;
}

/* Replace the selection with `bytes` (already checked), cut to fit the
 * limit at a character's start. True if anything changed. */
static bool replace(struct kui_edit *e, const char *bytes, size_t length, uint32_t limit)
{
    uint32_t lo = sel_lo(e), hi = sel_hi(e);
    /* what stays; the program may have lowered the limit below it (audit
     * 15: the unsigned difference wrapped and the limit went unkept) */
    uint32_t kept = e->len - (hi - lo);
    size_t room = kept >= limit ? 0 : limit - kept;
    if (length > room) {
        length = room;
        while (length > 0 && ((uint8_t)bytes[length] & 0xC0) == 0x80)
            length--;
    }
    if (lo == hi && length == 0)
        return false;
    uint32_t len = e->len - (hi - lo) + (uint32_t)length;
    if (!reserve(e, len))
        return false;
    memmove(e->text + lo + length, e->text + hi, e->len - hi);
    memcpy(e->text + lo, bytes, length);
    if (len < e->len)
        memset(e->text + len, 0, e->len - len);     /* nothing left behind */
    e->len = len;
    e->text[len] = '\0';
    e->caret = e->anchor = lo + (uint32_t)length;
    return true;
}

/* Keep only the characters a control takes: printable ones (and '\n' in a
 * text area; only digits and a leading '-' in a spin box). Writes into
 * `out` (as big as `in`); returns its length. */
static size_t filter(uint8_t kind, const char *in, size_t length, char *out)
{
    size_t n = 0;
    const char *p = in, *end = in + length;
    while (p < end) {
        const char *start = p;
        uint32_t c = gfx_utf8_next(&p, end);
        if (c == 0xFFFD && p - start == 1)
            continue;                           /* a broken byte */
        if (c == '\n' ? !multiline(kind) : (c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0)))
            continue;
        if (kind == KUI_SPINBOX && !(c >= '0' && c <= '9') && c != '-' && c != ':')
            continue;                           /* ':' for a time; checked when sent */
        memcpy(out + n, start, (size_t)(p - start));
        n += (size_t)(p - start);
    }
    return n;
}

static uint32_t prev_char(const struct kui_edit *e, uint32_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && ((uint8_t)e->text[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static uint32_t next_char(const struct kui_edit *e, uint32_t at)
{
    if (at >= e->len)
        return e->len;
    at++;
    while (at < e->len && ((uint8_t)e->text[at] & 0xC0) == 0x80)
        at++;
    return at;
}

/* A time typed as "H:MM", "HH:MM", "HHMM", "H" or "HH": minutes after
 * midnight; false if it is no time of day. */
static bool time_parse(const struct kui_edit *e, int64_t *out)
{
    int64_t h = 0, m = 0;
    uint32_t i = 0, digits = 0, colon = e->len;
    for (uint32_t k = 0; k < e->len; k++) {
        if (e->text[k] == ':') {
            if (colon != e->len)
                return false;                   /* two colons */
            colon = k;
        } else if (e->text[k] < '0' || e->text[k] > '9') {
            return false;
        } else {
            digits++;
        }
    }
    if (digits == 0 || digits > 4)
        return false;
    if (colon != e->len) {                      /* H:MM or HH:MM */
        if (colon == 0 || colon > 2 || e->len - colon - 1 != 2)
            return false;
        for (; i < colon; i++)
            h = h * 10 + (e->text[i] - '0');
        m = (e->text[colon + 1] - '0') * 10 + (e->text[colon + 2] - '0');
    } else if (digits <= 2) {                   /* hours alone */
        for (; i < e->len; i++)
            h = h * 10 + (e->text[i] - '0');
    } else {                                    /* HMM or HHMM */
        for (; i < e->len - 2; i++)
            h = h * 10 + (e->text[i] - '0');
        m = (e->text[e->len - 2] - '0') * 10 + (e->text[e->len - 1] - '0');
    }
    if (h > 23 || m > 59)
        return false;
    *out = h * 60 + m;
    return true;
}

/* Words, for Ctrl+arrows and Ctrl+Backspace/Delete: letters, digits,
 * '_' and every character beyond ASCII (other scripts' letters) are a
 * word's; the rest (spaces, punctuation) are between words. */
static bool word_byte(uint8_t b)
{
    return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') ||
           b == '_' || b >= 0x80;
}

/* The start of the word before `at` (over the gap before it). */
static uint32_t word_back(const struct kui_edit *e, uint32_t at)
{
    while (at > 0 && !word_byte((uint8_t)e->text[at - 1]))
        at = prev_char(e, at);
    while (at > 0 && word_byte((uint8_t)e->text[at - 1]))
        at = prev_char(e, at);
    return at;
}

/* The start of the next word after `at` (over the rest of this word and
 * the gap), or the end. */
static uint32_t word_on(const struct kui_edit *e, uint32_t at)
{
    while (at < e->len && word_byte((uint8_t)e->text[at]))
        at = next_char(e, at);
    while (at < e->len && !word_byte((uint8_t)e->text[at]))
        at = next_char(e, at);
    return at;
}

/* Choose the word around the caret (a double-click): from its start to
 * its end; between words, the gap; a password, all of it (its words
 * don't show). */
void kui__edit_word(struct kui_ui *ui, int32_t c)
{
    struct kui_edit *e = kui__edit_of(ui, c);
    if (e == NULL || e->len == 0)
        return;
    if (e->secret) {
        e->anchor = 0;
        e->caret = e->len;
        return;
    }
    uint32_t at = e->caret;
    bool word = (at < e->len && word_byte((uint8_t)e->text[at])) ||
                (at > 0 && word_byte((uint8_t)e->text[at - 1]));
    uint32_t lo = at, hi = at;
    while (lo > 0 && word_byte((uint8_t)e->text[lo - 1]) == word &&
           (word || e->text[lo - 1] != '\n'))
        lo = prev_char(e, lo);
    while (hi < e->len && word_byte((uint8_t)e->text[hi]) == word &&
           (word || e->text[hi] != '\n'))
        hi = next_char(e, hi);
    e->anchor = lo;
    e->caret = hi;
    e->goal_x = -1;
}

/* A spin box's typed text, as its value: false if it isn't a number (or,
 * for a time picker, a time). */
static bool spin_parse(const struct kui_node *n, const struct kui_edit *e, int64_t *out)
{
    if (is_time(n))
        return time_parse(e, out);
    int64_t v = 0;
    uint32_t i = 0;
    bool minus = e->len > 0 && e->text[0] == '-';
    if (minus)
        i = 1;
    if (i == e->len)
        return false;
    for (; i < e->len; i++) {
        if (e->text[i] < '0' || e->text[i] > '9' || v > 100000000000ll)
            return false;
        v = v * 10 + (e->text[i] - '0');
    }
    *out = minus ? -v : v;
    return true;
}

/* Send a spin box's value (typed and committed, or stepped; K566: or
 * set by kui_act_value, so the source and agent are the caller's). False
 * only when the message didn't fit the queue. */
static bool spin_send(struct kui_ui *ui, int32_t c, struct kui_edit *e, int64_t value,
                      enum kui_source source, uint32_t agent)
{
    const struct kui_node *n = &ui->nodes[c];
    e->dirty = false;
    char text[SPIN_TEXT + 1];
    format_value(n, text, sizeof text, (int32_t)spin_clamp(n, value));
    set_text(e, text, strlen(text), SPIN_TEXT);
    if (n->p.msg == 0)
        return true;
    struct kui_msg m = { .size = sizeof m, .msg = n->p.msg, .element = n->id,
                         .source = source, .agent = source == KUI_SOURCE_AGENT ? agent : 0,
                         .value = spin_clamp(n, value) };
    if (!kui__post(ui, &m))
        return false;
    e->pending++;
    return true;
}

int kui__spin_set(struct kui_ui *ui, int32_t c, int64_t value, enum kui_source source,
                  uint32_t agent)
{
    struct kui_edit *e = kui__edit_of(ui, c);
    if (e == NULL)
        return -ENOMEM;
    if (!spin_send(ui, c, e, value, source, agent))
        return -ENOSPC;
    kui__changed(ui);                       /* the box shows it now */
    return 0;
}

void kui__spin_step(struct kui_ui *ui, int32_t c, int direction)
{
    struct kui_edit *e = kui__edit_of(ui, c);
    if (e == NULL)
        return;
    const struct kui_node *n = &ui->nodes[c];
    int64_t step = n->p.step > 0 ? n->p.step : 1, v = n->p.value;
    if (e->dirty)
        spin_parse(n, e, &v);
    (void)spin_send(ui, c, e, v + direction * step, KUI_SOURCE_PERSON, 0);
}

/* The keyboard left a spin box: what was typed counts (or is undone). */
void kui__edit_leave(struct kui_ui *ui, kui_id id)
{
    int32_t c = kui__node_of(ui, id);
    if (c == KUI_NONE || ui->nodes[c].kind != KUI_SPINBOX)
        return;
    struct kui_edit *e = kui__edit_of(ui, c);
    int64_t v;
    if (e == NULL || !e->dirty)
        return;
    if (spin_parse(&ui->nodes[c], e, &v))
        (void)spin_send(ui, c, e, v, KUI_SOURCE_PERSON, 0);
    else
        e->dirty = false;                   /* not a number: the value stays */
}

static void copy_out(struct kui_ui *ui, const struct kui_edit *e)
{
    if (e->secret || ui->clipboard.put == NULL || sel_lo(e) == sel_hi(e))
        return;                             /* a password is never copied */
    ui->clipboard.put(ui->clipboard.user, e->text + sel_lo(e), sel_hi(e) - sel_lo(e));
}

/* Typed text (the platform's KUI_EV_TEXT, a paste, an agent). */
static bool insert(struct kui_ui *ui, int32_t c, struct kui_edit *e, const char *bytes,
                   size_t length)
{
    /* calloc: musl's gcc can't see that filter() writes what is read. */
    char *clean = calloc(length > 0 ? length : 1, 1);
    if (clean == NULL) {
        kui__fail(ui, -ENOMEM);
        return false;
    }
    size_t n = filter(ui->nodes[c].kind, bytes, length, clean);
    bool changed = replace(e, clean, n, max_of(&ui->nodes[c]));
    volatile char *wipe = clean;                /* it may be a password */
    for (size_t i = 0; i < n; i++)
        wipe[i] = 0;
    free(clean);
    return changed;
}

bool kui__edit_text(struct kui_ui *ui, int32_t c, const char *bytes, size_t length)
{
    struct kui_edit *e = kui__edit_of(ui, c);
    if (e == NULL || bytes == NULL || length == 0 || length > KUI_TEXT_MAX)
        return false;
    if (!insert(ui, c, e, bytes, length))
        return true;
    if (ui->nodes[c].kind == KUI_SPINBOX)
        e->dirty = true;                    /* sent on Enter or leaving */
    else
        post_text(ui, c, e, KUI_EDIT_CHANGED, KUI_SOURCE_PERSON, 0);
    e->goal_x = -1;
    return true;
}

bool kui__edit_key(struct kui_ui *ui, int32_t c, const struct kui_event *ev)
{
    struct kui_edit *e = kui__edit_of(ui, c);
    if (e == NULL)
        return false;
    const struct kui_node *n = &ui->nodes[c];
    bool shift = (ev->modifiers & KUI_MOD_SHIFT) != 0, ctrl = (ev->modifiers & KUI_MOD_CTRL) != 0;
    bool changed = false, moved = false;
    uint32_t to = e->caret;
    int32_t goal = -1;
    switch (ev->key) {
    case KUI_KEY_LEFT:
        /* a password's words aren't shown: Ctrl goes to its start */
        to = !shift && !ctrl && sel_lo(e) != sel_hi(e) ? sel_lo(e)
           : ctrl ? (e->secret ? 0 : word_back(e, e->caret)) : prev_char(e, e->caret);
        moved = true;
        break;
    case KUI_KEY_RIGHT:
        to = !shift && !ctrl && sel_lo(e) != sel_hi(e) ? sel_hi(e)
           : ctrl ? (e->secret ? e->len : word_on(e, e->caret)) : next_char(e, e->caret);
        moved = true;
        break;
    case KUI_KEY_HOME:
        to = ctrl || !multiline(n->kind) ? 0 : line_start(e, e->caret);
        moved = true;
        break;
    case KUI_KEY_END:
        to = ctrl || !multiline(n->kind) ? e->len : line_end(e, e->caret);
        moved = true;
        break;
    case KUI_KEY_UP:
    case KUI_KEY_DOWN:
        if (n->kind == KUI_SPINBOX) {
            kui__spin_step(ui, c, ev->key == KUI_KEY_UP ? 1 : -1);
            return true;
        }
        if (!multiline(n->kind))
            return false;
        {
            int32_t ed = editor_of(ui, c);
            const struct gfx_font *f = kui__font(ui, ed != KUI_NONE ? &ui->nodes[ed] : n);
            goal = e->goal_x >= 0 ? e->goal_x : x_of(ui, f, n, e, e->caret);
            uint32_t here = line_start(e, e->caret);
            if (ev->key == KUI_KEY_UP) {
                to = here == 0 ? 0 : at_x(ui, f, n, e, line_start(e, here - 1), goal);
            } else {
                uint32_t end = line_end(e, e->caret);
                to = end == e->len ? e->len : at_x(ui, f, n, e, end + 1, goal);
            }
        }
        moved = true;
        break;
    case KUI_KEY_SPACE:
        /* The Space key comes as a key, not as text (it presses a focused
         * button); in a text box it types a space. Ctrl or Alt with it
         * is a shortcut, never typed. */
        if (ev->modifiers & (KUI_MOD_CTRL | KUI_MOD_ALT))
            return false;
        return kui__edit_text(ui, c, " ", 1);
    case KUI_KEY_BACKSPACE:
    case KUI_KEY_DELETE:
        if (sel_lo(e) == sel_hi(e)) {
            /* Ctrl: the word (a password's: all of it that way) */
            if (ev->key == KUI_KEY_BACKSPACE)
                e->anchor = !ctrl ? prev_char(e, e->caret)
                          : e->secret ? 0 : word_back(e, e->caret);
            else
                e->anchor = !ctrl ? next_char(e, e->caret)
                          : e->secret ? e->len : word_on(e, e->caret);
        }
        changed = replace(e, "", 0, max_of(n));
        break;
    case KUI_KEY_ENTER:
        if (multiline(n->kind))
            changed = replace(e, "\n", 1, max_of(n));
        else if (n->kind == KUI_SPINBOX)
            kui__edit_leave(ui, n->id);
        else
            post_text(ui, c, e, KUI_EDIT_SUBMIT, KUI_SOURCE_PERSON, 0);
        if (!multiline(n->kind))
            return true;
        break;
    case KUI_KEY_ESCAPE:
        if (n->kind == KUI_FIELD && n->p.variant == KUI_FIELD_SEARCH && e->len > 0) {
            e->anchor = 0;
            e->caret = e->len;
            changed = replace(e, "", 0, max_of(n));
            break;
        }
        if (n->kind == KUI_SPINBOX && e->dirty) {
            e->dirty = false;               /* undo the typing */
            char text[SPIN_TEXT + 1];
            format_value(n, text, sizeof text, n->p.value);
            set_text(e, text, strlen(text), SPIN_TEXT);
            return true;
        }
        return false;
    case 'a':
        if (!ctrl)
            return false;
        e->anchor = 0;
        e->caret = e->len;
        return true;
    case 'c':
    case 'x':
        /* 1.1: with Shift, or with nothing chosen to copy, it is the
         * program's (Search copies the chosen file's path) */
        if (!ctrl || (ev->modifiers & KUI_MOD_SHIFT) || sel_lo(e) == sel_hi(e))
            return false;
        copy_out(ui, e);
        if (ev->key == 'x' && !e->secret)
            changed = replace(e, "", 0, max_of(n));
        if (!changed)
            return true;
        break;
    case 'v': {
        if (!ctrl)
            return false;
        if (ui->clipboard.get == NULL)
            return true;
        uint32_t limit = max_of(n);
        char *paste = malloc((size_t)limit + 1);
        if (paste == NULL) {
            kui__fail(ui, -ENOMEM);
            return true;
        }
        long got = ui->clipboard.get(ui->clipboard.user, paste, limit);
        if (got > 0) {
            size_t length = (size_t)got > limit ? limit : (size_t)got;
            if (!multiline(n->kind))        /* a line box takes the first line */
                for (size_t i = 0; i < length; i++)
                    if (paste[i] == '\n' || paste[i] == '\r') {
                        length = i;
                        break;
                    }
            changed = insert(ui, c, e, paste, length);
        }
        /* it may be a password, or one the person copied (audit 15): wiped
         * like the edit buffers (K522) before it goes back to the heap */
        volatile char *wipe = paste;
        for (size_t i = 0; i < (size_t)limit + 1; i++)
            wipe[i] = 0;
#ifdef KUI_HOST
        if (kui__test_paste_freed != NULL)
            kui__test_paste_freed(paste, (size_t)limit + 1);
#endif
        free(paste);
        if (!changed)
            return true;
        break;
    }
    default:
        return false;
    }
    if (moved) {
        e->caret = to;
        if (!shift)
            e->anchor = to;
        e->goal_x = goal;
        return true;
    }
    e->goal_x = -1;
    if (changed) {
        if (n->kind == KUI_SPINBOX)
            e->dirty = true;
        else
            post_text(ui, c, e, KUI_EDIT_CHANGED, KUI_SOURCE_PERSON, 0);
    }
    return true;
}

/* A press (or, with `extend`, a drag) at (x, y) in text control c. */
void kui__edit_pointer(struct kui_ui *ui, int32_t c, int32_t x, int32_t y, bool extend)
{
    struct kui_edit *e = kui__edit_of(ui, c);
    int32_t ed = editor_of(ui, c);
    if (e == NULL || ed == KUI_NONE)
        return;
    const struct kui_node *box = &ui->nodes[ed], *n = &ui->nodes[c];
    const struct gfx_font *f = kui__font(ui, box);
    uint32_t from = 0;
    if (multiline(n->kind)) {
        int32_t line = (y - box->r.y + e->scroll_y) / (f->line_height > 0 ? f->line_height : 1);
        for (int32_t k = 0; k < line && from < e->len; k++) {
            uint32_t end = line_end(e, from);
            if (end == e->len)
                break;
            from = end + 1;
        }
    }
    e->caret = at_x(ui, f, n, e, from, x - box->r.x + e->scroll_x);
    if (!extend)
        e->anchor = e->caret;
    e->goal_x = -1;
}

/* ------------------------------------------------------- an agent types -- */

/* kui_act_text's work, after the agent rules (core.c). */
int kui__act_text(kui_ui *ui, kui_id id, const char *text, size_t length, enum kui_source source,
                  uint32_t agent)
{
    if (source > KUI_SOURCE_AGENT || (text == NULL && length > 0))
        return -EINVAL;
    int32_t c = kui__node_of(ui, id);
    if (c == KUI_NONE || ui->building)
        return -ENOENT;
    const struct kui_node *n = &ui->nodes[c];
    if (n->kind == KUI_PASSWORD || (n->p.flags & KUI_DISABLED))
        return -EPERM;
    if (n->kind != KUI_FIELD && n->kind != KUI_TEXTAREA)
        return -ENOSYS;
    if (length > max_of(n))
        return -E2BIG;
    const char *p = text, *end = text + length;
    while (p < end) {
        const char *start = p;
        uint32_t ch = gfx_utf8_next(&p, end);
        if ((ch == 0xFFFD && (p - start != 3 || (uint8_t)*start != 0xEF)) ||
            (ch == '\n' ? !multiline(n->kind) : ch < 0x20 || ch == 0x7F))
            return -EINVAL;
    }
    struct kui_edit *e = kui__edit_of(ui, c);
    if (e == NULL)
        return -ENOMEM;
    /* audit 15 (F10, docs/AI.md 3.1): this hand's message carries its own
     * text, and a message of the person's still waiting keeps the text as
     * the person left it - so neither gives the other's words under its
     * own name, however late the program takes them (core.c kui_message).
     * Made before anything changes: no memory refuses the whole act. */
    struct kui__text_copy *own = NULL, *before = NULL;
    int32_t waiting = -1;
    if (n->p.msg != 0) {
        own = kui__copy_text(text, (uint32_t)length);
        waiting = e->pending > 0 ? kui__live_text_slot(ui, n->id) : -1;
        if (waiting >= 0)
            before = kui__copy_text(e->text != NULL ? e->text : "", e->text != NULL ? e->len : 0);
        if (own == NULL || (waiting >= 0 && before == NULL)) {
            kui__copy_free(own);
            kui__copy_free(before);
            return -ENOMEM;
        }
    }
    /* K1344: a message the program took already may point into the box's
     * buffer, promised to stay until the next event or kui_end: that
     * buffer is set aside, not moved or overwritten. */
    if (kui__edit_lend_check(ui, e, (uint32_t)length) < 0 ||
        !set_text(e, text, length, max_of(n))) {
        kui__copy_free(own);
        kui__copy_free(before);
        return -ENOMEM;
    }
    if (before != NULL)
        kui__keep_text(ui, waiting, before);
    kui__changed(ui);                       /* the box shows it now */
    if (n->p.msg == 0)
        return 0;
    struct kui_msg m = {
        .size = sizeof m, .msg = n->p.msg, .element = n->id, .source = source,
        .agent = source == KUI_SOURCE_AGENT ? agent : 0, .value = KUI_EDIT_CHANGED,
    };
    if (!kui__post_owned(ui, &m, own)) {
        kui__copy_free(own);
        return -ENOSPC;
    }
    e->pending++;
    return 0;
}

/* ------------------------------------------------------------ drawing -- */

uint64_t kui__edit_look(const struct kui_ui *ui, int32_t part)
{
    const struct kui_node *box = &ui->nodes[part];
    if (box->owner == KUI_NONE)
        return 0;
    const struct kui_node *c = &ui->nodes[box->owner];
    const struct kui_edit *e = edit_at(ui, box->owner);
    if (e == NULL)
        return 1;
    uint64_t h = 0xCBF29CE484222325ull;
    const uint32_t numbers[] = { e->len, e->caret, e->anchor, (uint32_t)e->scroll_x,
                                 (uint32_t)e->scroll_y, c->id == ui->focus,
                                 ui->window_active, ui->reveal == c->id, c->text_len,
                                 c->id == ui->focus && ui->caret_off };
    for (size_t k = 0; k < sizeof numbers / sizeof numbers[0]; k++) {
        h ^= numbers[k];
        h *= 0x100000001B3ull;
    }
    for (uint32_t k = 0; k < e->len; k++) {
        h ^= (uint8_t)e->text[k];
        h *= 0x100000001B3ull;
    }
    return h;
}

void kui__edit_paint(const struct kui_ui *ui, struct gfx_surface *s, int32_t part,
                     const struct kui_visual *v)
{
    const struct kui_node *box = &ui->nodes[part];
    if (box->owner == KUI_NONE)
        return;
    const struct kui_node *c = &ui->nodes[box->owner];
    const struct kui_edit *e = edit_at(ui, box->owner);
    if (e == NULL || gfx_rect_empty(box->r))
        return;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, box->r));
    const struct gfx_font *f = kui__font(ui, box);
    bool focused = c->id == ui->focus && ui->window_active;
    bool lines = multiline(c->kind), dots = shown_as_dots(ui, c, e);
    int32_t lh = f->line_height;
    int32_t top = lines ? box->r.y - e->scroll_y : box->r.y + (box->r.h - lh) / 2;
    if (e->len == 0 && c->placeholder_len > 0)  /* kept in the frame's text */
        gfx_draw_text_n(s, f, box->r.x, top, ui->text + c->placeholder, c->placeholder_len,
                        ui->theme.color[KUI_C_TEXT_3]);
    uint32_t lo = sel_lo(e), hi = sel_hi(e);
    uint32_t sel = focused ? ui->theme.color[KUI_C_TEXT_SELECTION]
                           : ui->theme.color[KUI_C_TEXT_SELECTION_AWAY];
    int32_t dot = kui__px(ui, DOT_POINTS);
    uint32_t start = 0;
    for (int32_t line = 0; start <= e->len; line++) {
        uint32_t end = lines ? line_end(e, start) : e->len;
        int32_t y = top + line * lh;
        if (y < box->r.y + box->r.h && y + lh > box->r.y) {
            int32_t x0 = box->r.x - e->scroll_x;
            struct gfx_rect chosen = { 0, 0, 0, 0 };
            if (lo != hi && hi >= start && lo <= end) {
                uint32_t a = lo > start ? lo : start, b = hi < end ? hi : end;
                int32_t xa = x0 + x_of(ui, f, c, e, a), xb = x0 + x_of(ui, f, c, e, b);
                if (b == end && hi > end)
                    xb += kui__px(ui, 4);   /* the line's end is selected */
                if (xb > xa) {
                    chosen = gfx_rect_make(xa, y, xb - xa, lh);
                    gfx_fill_rect(s, chosen, sel);
                }
            }
            /* 1.5: under high contrast the selected text is drawn again in
             * an ink that contrasts with the selection (black on the cyan),
             * clipped to it */
            int passes = kui__forced(ui) && !gfx_rect_empty(chosen) ? 2 : 1;
            for (int pass = 0; pass < passes; pass++) {
                uint32_t ink = v->color;
                if (pass == 1) {
                    ink = kui__ink_on(ui, v->color, sel, 70);
                    gfx_set_clip(s, gfx_rect_intersect(gfx_rect_intersect(saved, box->r), chosen));
                }
                if (dots) {
                    int32_t r = kui__px(ui, 3), k = 0;
                    for (uint32_t i = start; i < end; i++)
                        if (((uint8_t)e->text[i] & 0xC0) != 0x80) {
                            gfx_fill_circle(s, (float)(x0 + k * dot + dot / 2),
                                            (float)(y + lh / 2), (float)r, ink);
                            k++;
                        }
                } else if (end > start) {
                    gfx_draw_text_n(s, f, x0, y, e->text + start, end - start, ink);
                }
                if (pass == 1)
                    gfx_set_clip(s, gfx_rect_intersect(saved, box->r));
            }
            if (focused && !ui->caret_off && e->caret >= start && e->caret <= end) {
                int32_t cx = x0 + x_of(ui, f, c, e, e->caret);
                /* 1.5: on the selection under high contrast the caret takes
                 * the ink that contrasts with it (black on the cyan, not
                 * white at 1.3:1); a mark, so 3:1 */
                uint32_t caret = ui->theme.color[KUI_C_TEXT];
                if (kui__forced(ui) && cx >= chosen.x && cx < chosen.x + chosen.w)
                    caret = kui__ink_on(ui, caret, sel, 30);
                gfx_draw_vline(s, cx, y + 1, lh - 2, caret);
            }
        }
        if (!lines || end >= e->len)
            break;
        start = end + 1;
    }
    gfx_set_clip(s, saved);
}
