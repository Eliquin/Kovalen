/*
 * view.c - the editing area: where things go, what is visible, and
 * painting the text with its selection, the find matches and the caret.
 *
 * GEOMETRY
 * The text is drawn on a grid: every character is one CELL wide
 * (fonts.cell pixels - the document font is monospaced) and one row
 * high. So "which character is under the mouse" and "where does the caret
 * go" are divisions, not text measurements, and a line's pixel width is
 * its column count times the cell width. A tab spans to the next multiple
 * of the tab width.
 *
 *     +------------------------------------------+
 *     | menu bar                                  |
 *     +------------------------------------------+
 *     | find bar (when open)                      |
 *     +--------------------------------------+---+
 *     | text  (top_line, scroll_x)           | v |
 *     |                                      | b |
 *     +--------------------------------------+---+
 *     | horizontal scrollbar                 |   |  <- corner
 *     +--------------------------------------+---+
 *     | status bar                               |
 *     +------------------------------------------+
 *
 * ROWS
 * Without word wrap a screen row is a line. With word wrap a line takes
 * one or more rows (columns.c cuts them), and the view's position is a
 * line AND a row of it (top_line, top_row). Everything here walks screen
 * rows through visible_rows(), so both modes share the painting and the
 * hit testing. The vertical scrollbar counts lines in both modes - with
 * wrapping its unit is a line, not a row: knowing how many rows a 50 MB
 * file wraps into would mean measuring all of it.
 *
 * DAMAGE
 * Nothing is painted directly in response to input. Code that changes
 * something calls view_damage*() with the area that must change; the main
 * loop then repaints exactly those rectangles (in z-order: text, bars,
 * menus, dialog) and presents only them. Typing a letter repaints one
 * row and the status bar - a few thousand pixels, not the whole window.
 *
 * COST
 * Painting looks only at the characters on the screen: a long line is
 * entered at the first visible column through the column cache, not
 * walked from its start, so a 10 MB line scrolled to its end paints as
 * fast as a short one.
 */
#include "notepad.h"

/* --------------------------------------------------------------- layout -- */

static int32_t line_height(void)
{
    return fonts.line;
}

/* Pixels needed to show the widest line, plus room for the caret after it. */
static int64_t content_width(const struct document *doc)
{
    return TEXT_PAD_X + ((int64_t)doc->widest + 2) * fonts.cell;
}

/* One row on the screen. */
struct vrow {
    size_t line, row;       /* the line, and which of its rows             */
    size_t start, end;      /* its text: [start, end)                      */
    bool   last;            /* the line's last row                         */
};

/* Enough for a 4096-pixel high window at the smallest font. */
#define VROWS_MAX 320
static struct vrow vrows[VROWS_MAX];

/* The rows from the top of the view: at most `max`; returns how many. */
static int visible_rows(const struct view *v, const struct document *doc, int max)
{
    const struct text_buffer *tb = &doc->text;
    size_t lines = tb_lines(tb);
    if (max > VROWS_MAX)
        max = VROWS_MAX;
    int count = 0;
    size_t line = v->top_line, row = v->wrap ? v->top_row : 0;
    size_t start = SIZE_MAX;
    while (count < max && line < lines) {
        size_t line_end = tb_line_end(tb, line);
        if (start == SIZE_MAX) {
            start = row == 0 ? tb_line_start(tb, line)
                             : doc_wrap_row_start(doc, line, row, v->wrap_width);
            if (start == SIZE_MAX) {          /* (a row that is gone: from row 0) */
                row = 0;
                start = tb_line_start(tb, line);
            }
        }
        size_t end = v->wrap ? doc_wrap_row_end(doc, start, line_end, v->wrap_width) : line_end;
        struct vrow *r = &vrows[count++];
        r->line = line;
        r->row = row;
        r->start = start;
        r->end = end;
        r->last = end >= line_end;
        if (r->last) {
            line++;
            row = 0;
            start = SIZE_MAX;
        } else {
            row++;
            start = end;
        }
    }
    return count;
}

/* Is the whole document shown, from its very start? (Word wrap: then no
 * vertical scrollbar is needed.) */
static bool all_visible(const struct view *v, const struct document *doc)
{
    if (v->top_line != 0 || v->top_row != 0)
        return false;
    int n = visible_rows(v, doc, v->rows + 1);
    return n <= v->rows && (n == 0 || (vrows[n - 1].line + 1 == tb_lines(&doc->text) &&
                                       vrows[n - 1].last));
}

/* Columns per row with word wrap for a text area this wide. */
static int32_t wrap_columns(int32_t text_w)
{
    int32_t c = (text_w - TEXT_PAD_X - fonts.cell) / fonts.cell;
    return c > 8 ? c : 8;
}

/* With word wrap: the last row of a line. */
static size_t last_row_of(const struct view *v, const struct document *doc, size_t line)
{
    size_t start;
    return doc_wrap_locate(doc, tb_line_end(&doc->text, line), v->wrap_width, &start);
}

void view_layout(struct view *v, const struct document *doc)
{
    int32_t w = v->width, h = v->height;
    v->menu_bar = gfx_rect_make(0, 0, w, MENU_BAR_H);
    v->find = gfx_rect_make(0, MENU_BAR_H, w, v->find_h);
    v->status = gfx_rect_make(0, h - STATUS_H, w, STATUS_H);
    int32_t top = MENU_BAR_H + v->find_h, bottom = h - STATUS_H;
    if (bottom < top)
        bottom = top;
    int32_t area_h = bottom - top;
    int64_t lines = (int64_t)tb_lines(&doc->text);
    if (v->top_line >= (size_t)lines) {
        v->top_line = (size_t)lines - 1;
        v->top_row = 0;
    }
    bool need_v = false, need_h = false;

    if (v->wrap) {
        /* No horizontal scrolling; the vertical bar only when the text
         * does not all fit (its width changes the rows: decide twice). */
        v->scroll_x = 0;
        v->rows = area_h / line_height() > 1 ? area_h / line_height() : 1;
        /* (all_visible looks at rows only from the very top, without the
         * row cache: trying a width here doesn't throw the cache away.) */
        for (int pass = 0; pass < 2; pass++) {
            v->wrap_width = wrap_columns(w - (need_v ? SCROLLBAR_SIZE : 0));
            need_v = !all_visible(v, doc) && w > 2 * SCROLLBAR_SIZE;
        }
        v->wrap_width = wrap_columns(w - (need_v ? SCROLLBAR_SIZE : 0));
        /* The top row may be gone (the text changed, or the width did). */
        if (v->top_row > 0 && doc_wrap_row_start(doc, v->top_line, v->top_row,
                                                 v->wrap_width) == SIZE_MAX)
            v->top_row = last_row_of(v, doc, v->top_line);
    } else {
        /* Which scrollbars are needed? Each one takes room from the other
         * direction, so decide twice: showing the vertical bar can make
         * the lines too wide, and the horizontal bar too few rows fit. */
        for (int pass = 0; pass < 2; pass++) {
            int32_t text_w = w - (need_v ? SCROLLBAR_SIZE : 0);
            int32_t text_h = area_h - (need_h ? SCROLLBAR_SIZE : 0);
            need_h = content_width(doc) > text_w && area_h > 2 * SCROLLBAR_SIZE;
            need_v = lines > text_h / line_height() && w > 2 * SCROLLBAR_SIZE;
        }
        v->top_row = 0;
    }
    int32_t text_w = w - (need_v ? SCROLLBAR_SIZE : 0);
    int32_t text_h = area_h - (need_h ? SCROLLBAR_SIZE : 0);
    if (text_w < 0) text_w = 0;
    if (text_h < 0) text_h = 0;
    v->text = gfx_rect_make(0, top, text_w, text_h);
    v->rows = text_h / line_height();
    if (v->rows < 1)
        v->rows = 1;

    v->vbar.vertical = true;
    v->vbar.rect = need_v ? gfx_rect_make(text_w, top, SCROLLBAR_SIZE, text_h)
                          : gfx_rect_make(0, 0, 0, 0);
    v->vbar.total = v->wrap ? lines + v->rows - 1 : lines;
    v->vbar.visible = v->rows;
    v->hbar.vertical = false;
    v->hbar.rect = need_h ? gfx_rect_make(0, top + text_h, text_w, SCROLLBAR_SIZE)
                          : gfx_rect_make(0, 0, 0, 0);
    v->hbar.total = content_width(doc);
    v->hbar.visible = text_w;
    v->corner = need_v && need_h ? gfx_rect_make(text_w, top + text_h, SCROLLBAR_SIZE,
                                                 SCROLLBAR_SIZE)
                                 : gfx_rect_make(0, 0, 0, 0);

    /* Keep the scroll position valid for the new size. */
    if (!v->wrap) {
        int64_t max_top = lines - v->rows;
        if ((int64_t)v->top_line > max_top)
            v->top_line = max_top > 0 ? (size_t)max_top : 0;
        int64_t max_x = content_width(doc) - text_w;
        if (v->scroll_x > max_x)
            v->scroll_x = max_x > 0 ? max_x : 0;
        if (v->scroll_x < 0)
            v->scroll_x = 0;
    }
    v->vbar.position = (int64_t)v->top_line;
    v->hbar.position = v->scroll_x;
}

/* --------------------------------------------------------------- damage -- */

void view_damage(struct view *v, struct gfx_rect r)
{
    r = gfx_rect_intersect(r, gfx_rect_make(0, 0, v->width, v->height));
    if (gfx_rect_empty(r))
        return;
    /* Merge with an overlapping rectangle; if the list is full, merge
     * everything into one (rare: it only costs some extra pixels). */
    for (int i = 0; i < v->damage_count; i++)
        if (gfx_rect_overlaps(v->damage[i], r)) {
            v->damage[i] = gfx_rect_union(v->damage[i], r);
            return;
        }
    if (v->damage_count == (int)(sizeof v->damage / sizeof v->damage[0])) {
        for (int i = 1; i < v->damage_count; i++)
            v->damage[0] = gfx_rect_union(v->damage[0], v->damage[i]);
        v->damage[0] = gfx_rect_union(v->damage[0], r);
        v->damage_count = 1;
        return;
    }
    v->damage[v->damage_count++] = r;
}

void view_damage_all(struct view *v)
{
    v->damage[0] = gfx_rect_make(0, 0, v->width, v->height);
    v->damage_count = 1;
}

void view_damage_lines(struct view *v, size_t first, size_t last)
{
    if (last < first) {
        size_t t = first;
        first = last;
        last = t;
    }
    if (last < v->top_line)
        return;
    int32_t y0 = -1, y1 = -1;
    if (v->wrap) {
        /* The screen rows of those lines (a line may be several). */
        int n = v->doc != NULL ? visible_rows(v, v->doc, v->rows + 1) : 0;
        for (int i = 0; i < n; i++)
            if (vrows[i].line >= first && vrows[i].line <= last) {
                if (y0 < 0)
                    y0 = v->text.y + i * line_height();
                y1 = v->text.y + (i + 1) * line_height();
            }
        if (n == 0 || (last >= vrows[n - 1].line && y0 >= 0))
            y1 = v->text.y + v->text.h;     /* and anything below them */
        if (y0 < 0)
            return;
    } else {
        if (first >= v->top_line + (size_t)v->rows + 1)
            return;
        if (first < v->top_line)
            first = v->top_line;
        size_t end = v->top_line + (size_t)v->rows + 1;
        if (last >= end)
            last = end - 1;
        y0 = v->text.y + (int32_t)(first - v->top_line) * line_height();
        y1 = v->text.y + (int32_t)(last - v->top_line + 1) * line_height();
    }
    struct gfx_rect r = gfx_rect_make(v->text.x, y0, v->text.w, y1 - y0);
    view_damage(v, gfx_rect_intersect(r, v->text));
}

/* ------------------------------------------------------------- scrolling -- */

/* Word wrap: step (line, row) by `k` rows down; false if the end came
 * first (then it is the last row). */
static bool rows_forward(const struct view *v, const struct document *doc, size_t *line,
                         size_t *row, int64_t k)
{
    size_t lines = tb_lines(&doc->text);
    while (k > 0) {
        if (doc_wrap_row_start(doc, *line, *row + 1, v->wrap_width) != SIZE_MAX) {
            (*row)++;
        } else if (*line + 1 < lines) {
            (*line)++;
            *row = 0;
        } else {
            return false;
        }
        k--;
    }
    return true;
}

/* Word wrap: step (line, row) by `k` rows up (stops at the very top). */
static void rows_back(const struct view *v, const struct document *doc, size_t *line,
                      size_t *row, int64_t k)
{
    while (k > 0) {
        if ((int64_t)*row >= k) {
            *row -= (size_t)k;
            return;
        }
        k -= (int64_t)*row + 1;
        if (*line == 0) {
            *row = 0;
            return;
        }
        (*line)--;
        *row = last_row_of(v, doc, *line);
    }
}

static void set_top(struct view *v, size_t line, size_t row, int64_t x)
{
    if (line == v->top_line && row == v->top_row && x == v->scroll_x)
        return;
    v->top_line = line;
    v->top_row = row;
    v->scroll_x = x;
    v->vbar.position = (int64_t)line;
    v->hbar.position = x;
    view_damage(v, v->text);
    view_damage(v, v->vbar.rect);
    view_damage(v, v->hbar.rect);
}

void view_scroll_to(struct view *v, const struct document *doc, int64_t top, int64_t x)
{
    int64_t lines = (int64_t)tb_lines(&doc->text);
    int64_t max_top = v->wrap ? lines - 1 : lines - v->rows;
    if (top > max_top) top = max_top;
    if (top < 0) top = 0;
    int64_t max_x = v->wrap ? 0 : content_width(doc) - v->text.w;
    if (x > max_x) x = max_x;
    if (x < 0) x = 0;
    size_t row = (size_t)top == v->top_line ? v->top_row : 0;
    set_top(v, (size_t)top, row, x);
}

void view_scroll_rows(struct view *v, const struct document *doc, int64_t rows)
{
    if (!v->wrap) {
        view_scroll_to(v, doc, (int64_t)v->top_line + rows, v->scroll_x);
        return;
    }
    size_t line = v->top_line, row = v->top_row;
    if (rows < 0) {
        rows_back(v, doc, &line, &row, -rows);
    } else {
        rows_forward(v, doc, &line, &row, rows);
        /* Not past the point where the last row is at the bottom. That
         * point is only looked for near the end: finding it means counting
         * the last line's rows, all of them (a 10 MB line has many). */
        size_t l = line, r = row;
        if (!rows_forward(v, doc, &l, &r, v->rows - 1)) {
            size_t end_line = tb_lines(&doc->text) - 1, end_row = last_row_of(v, doc, end_line);
            rows_back(v, doc, &end_line, &end_row, v->rows - 1);
            if (line > end_line || (line == end_line && row > end_row)) {
                line = end_line;
                row = end_row;
            }
        }
    }
    set_top(v, line, row, 0);
}

bool view_reveal_caret(struct view *v, const struct document *doc)
{
    size_t old_top = v->top_line, old_row = v->top_row;
    int64_t old_x = v->scroll_x;
    if (v->wrap) {
        size_t row_start;
        size_t line = tb_line_of(&doc->text, doc->caret);
        size_t row = doc_wrap_locate(doc, doc->caret, v->wrap_width, &row_start);
        if (line < v->top_line || (line == v->top_line && row < v->top_row)) {
            set_top(v, line, row, 0);
        } else {
            /* Is it within the screen's rows from the top? */
            size_t l = v->top_line, r = v->top_row;
            bool seen = false;
            for (int i = 0; i < v->rows; i++) {
                if (l == line && r == row) {
                    seen = true;
                    break;
                }
                if (l > line || !rows_forward(v, doc, &l, &r, 1))
                    break;
            }
            if (!seen) {
                rows_back(v, doc, &line, &row, v->rows - 1);
                set_top(v, line, row, 0);
            }
        }
        return old_top != v->top_line || old_row != v->top_row;
    }
    size_t line = tb_line_of(&doc->text, doc->caret);
    int64_t top = (int64_t)v->top_line;
    if ((int64_t)line < top)
        top = (int64_t)line;
    else if ((int64_t)line >= top + v->rows)
        top = (int64_t)line - v->rows + 1;

    /* Horizontally: when the caret leaves the view, jump by a quarter of
     * the width, so typing at the edge doesn't scroll on every key. */
    int64_t x = v->scroll_x;
    int64_t caret_x = TEXT_PAD_X + (int64_t)doc_column(doc, doc->caret) * fonts.cell;
    int64_t width = v->text.w;
    int64_t jump = width / 4 / fonts.cell * fonts.cell;
    if (caret_x - TEXT_PAD_X < x)
        x = caret_x - TEXT_PAD_X - jump;
    else if (caret_x + fonts.cell > x + width)
        x = caret_x + fonts.cell - width + jump;
    if (x < 0)
        x = 0;
    /* The caret may be past the widest line known so far (a long line
     * still being counted): allow scrolling to it. */
    int64_t lines = (int64_t)tb_lines(&doc->text);
    int64_t max_top = lines - v->rows;
    if (top > max_top) top = max_top;
    if (top < 0) top = 0;
    set_top(v, (size_t)top, 0, x);
    return old_top != v->top_line || old_x != v->scroll_x;
}

void view_center_caret(struct view *v, const struct document *doc)
{
    size_t line = tb_line_of(&doc->text, doc->caret), row = 0;
    if (v->wrap) {
        size_t row_start;
        row = doc_wrap_locate(doc, doc->caret, v->wrap_width, &row_start);
        rows_back(v, doc, &line, &row, v->rows / 2);
        set_top(v, line, row, 0);
    } else {
        int64_t top = (int64_t)line - v->rows / 2;
        view_scroll_to(v, doc, top, v->scroll_x);
    }
    view_reveal_caret(v, doc);
}

void view_set_wrap(struct view *v, const struct document *doc, bool wrap)
{
    if (v->wrap == wrap)
        return;
    v->wrap = wrap;
    v->top_row = 0;
    v->scroll_x = 0;
    view_layout(v, doc);
    view_center_caret(v, doc);
    view_damage_all(v);
}

/* ------------------------------------------------------------ hit tests -- */

/* In a wrapped row: the position nearest to `column` (row-relative). */
static size_t row_pos_at_column(const struct document *doc, size_t start, size_t end,
                                size_t column, bool nearest)
{
    size_t pos = start, col = 0;
    while (pos < end) {
        size_t size;
        uint32_t c = tb_char(&doc->text, pos, &size);
        if (size == 0)
            break;
        size_t next = c == '\t' ? (col / doc->tab_width + 1) * doc->tab_width : col + 1;
        if (next > column) {
            if (nearest && next - column < column - col)
                return pos + size;
            return pos;
        }
        col = next;
        pos += size;
    }
    return end;
}

/* The end a caret can stand at in a row: before the break of a wrapped
 * row (else it would be the next row's start), the line's end for the
 * last row. */
static size_t row_caret_end(const struct document *doc, const struct vrow *r)
{
    return r->last || r->end == r->start ? r->end : doc_prev_char(doc, r->end);
}

size_t view_pos_at(const struct view *v, const struct document *doc, int32_t x, int32_t y)
{
    int64_t dy = (int64_t)y - v->text.y;
    int64_t row = dy >= 0 ? dy / line_height() : -((-dy + line_height() - 1) / line_height());
    int64_t px = (int64_t)x - v->text.x - TEXT_PAD_X + v->scroll_x;
    int64_t column = px <= 0 ? 0 : (px + fonts.cell / 2) / fonts.cell;
    if (!v->wrap) {
        int64_t line = (int64_t)v->top_line + row;
        int64_t last = (int64_t)tb_lines(&doc->text) - 1;
        if (line < 0)
            return 0;                       /* above the first line: its start */
        if (line > last)
            return doc_length(doc);         /* below the last: the very end */
        return doc_pos_at_column(doc, (size_t)line, (size_t)column, true);
    }
    if (row < 0) {
        /* Above the view: the row above the top one. */
        size_t line = v->top_line, r = v->top_row;
        rows_back(v, doc, &line, &r, -row);
        size_t start = r == 0 ? tb_line_start(&doc->text, line)
                              : doc_wrap_row_start(doc, line, r, v->wrap_width);
        return start == SIZE_MAX ? 0 : start;
    }
    int n = visible_rows(v, doc, (int)(row + 1 < VROWS_MAX ? row + 1 : VROWS_MAX));
    if (n == 0)
        return 0;
    if (row >= n)
        return doc_length(doc);
    const struct vrow *r = &vrows[row];
    size_t pos = row_pos_at_column(doc, r->start, r->end, (size_t)column, true);
    size_t limit = row_caret_end(doc, r);
    return pos > limit ? limit : pos;
}

size_t view_vertical(struct view *v, struct document *doc, int64_t rows)
{
    if (!v->wrap)
        return doc_vertical(doc, rows);
    size_t row_start;
    size_t line = tb_line_of(&doc->text, doc->caret);
    size_t row = doc_wrap_locate(doc, doc->caret, v->wrap_width, &row_start);
    if (doc->goal_column < 0)
        doc->goal_column = (int64_t)doc_columns_between(doc, row_start, doc->caret, 0);
    if (rows < 0) {
        if (line == 0 && row == 0)
            return 0;
        rows_back(v, doc, &line, &row, -rows);
    } else if (!rows_forward(v, doc, &line, &row, rows)) {
        return doc_length(doc);
    }
    size_t line_end = tb_line_end(&doc->text, line);
    size_t start = row == 0 ? tb_line_start(&doc->text, line)
                            : doc_wrap_row_start(doc, line, row, v->wrap_width);
    struct vrow r = { line, row, start, doc_wrap_row_end(doc, start, line_end, v->wrap_width),
                      false };
    r.last = r.end >= line_end;
    size_t pos = row_pos_at_column(doc, r.start, r.end, (size_t)doc->goal_column, false);
    size_t limit = row_caret_end(doc, &r);
    return pos > limit ? limit : pos;
}

/* ------------------------------------------------------------- painting -- */

/* A control character, drawn as a small hollow box so it can be seen. */
static void draw_control(struct gfx_surface *s, int32_t x, int32_t y, uint32_t color)
{
    int32_t h = line_height();
    gfx_draw_rect(s, gfx_rect_make(x + 1, y + h / 4, fonts.cell - 2, h / 2), 1, color);
}

/* The find matches on the screen, found once per paint. */
#define MATCHES_MAX 512
static struct { size_t start, end; } matches[MATCHES_MAX];
static int match_count;

static void find_matches(const struct view *v, const struct document *doc, size_t from, size_t to)
{
    match_count = 0;
    if (v->highlight == NULL || v->highlight_length == 0)
        return;
    size_t pos = from, s, e;
    while (match_count < MATCHES_MAX &&
           doc_find_range(doc, v->highlight, v->highlight_length, pos, to, v->highlight_flags,
                          &s, &e)) {
        matches[match_count].start = s;
        matches[match_count].end = e;
        match_count++;
        pos = e > s ? e : s + 1;
    }
}

static bool in_match(size_t pos)
{
    for (int i = 0; i < match_count; i++)
        if (pos >= matches[i].start && pos < matches[i].end)
            return true;
    return false;
}

/* Paint one screen row at y. */
static void paint_row(struct view *v, const struct document *doc, const struct vrow *r,
                      int32_t y, struct gfx_rect clip)
{
    struct gfx_surface *s = v->surface;
    const struct text_buffer *tb = &doc->text;
    int32_t h = line_height();
    size_t sel_a = doc_sel_start(doc), sel_b = doc_sel_end(doc);
    uint32_t sel_color = v->focused ? COLOR_SELECTION : COLOR_SELECTION_DIM;
    int32_t text_y = y + (h - fonts.text->line_height) / 2;     /* the letters, centred */
    int64_t x0 = (int64_t)v->text.x + TEXT_PAD_X - v->scroll_x;
    int64_t right = (int64_t)clip.x + clip.w;
    int64_t caret_x = -1;
    size_t tab = doc->tab_width;

    /* Start at the first visible column, not at the line's start (a long
     * line scrolled sideways: the column cache finds it at once). */
    size_t pos = r->start, col = 0;
    if (!v->wrap && v->scroll_x > fonts.cell * 2) {
        size_t first = (size_t)((v->scroll_x - TEXT_PAD_X) / fonts.cell);
        first = first > tab ? first - tab : 0;
        pos = doc_pos_at_column(doc, r->line, first, false);
        col = doc_column(doc, pos);
    }
    while (pos < r->end) {
        int64_t x = x0 + (int64_t)col * fonts.cell;
        if (x >= right)
            break;                          /* the rest is off to the right */
        size_t size;
        uint32_t c = tb_char(tb, pos, &size);
        if (size == 0)
            break;
        size_t width = c == '\t' ? tab - col % tab : 1;
        if (pos == doc->caret)
            caret_x = x;
        int64_t x_end = x + (int64_t)width * fonts.cell;
        if (x_end > clip.x) {
            bool selected = pos >= sel_a && pos < sel_b;
            int32_t xi = (int32_t)x;
            if (selected)
                gfx_fill_rect(s, gfx_rect_make(xi, y, (int32_t)width * fonts.cell, h), sel_color);
            else if (match_count > 0 && in_match(pos))
                gfx_fill_rect(s, gfx_rect_make(xi, y, (int32_t)width * fonts.cell, h),
                              COLOR_MATCH);
            if (c == '\t' || c == ' ') {
                /* blank */
            } else if (c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0)) {
                draw_control(s, xi, y, selected ? COLOR_TEXT : COLOR_CONTROL_CHAR);
            } else {
                char bytes[4];
                size_t n = gfx_utf8_encode(c, bytes);
                gfx_draw_text_n(s, fonts.text, xi, text_y, bytes, n, COLOR_TEXT);
            }
        }
        col += width;
        pos += size;
    }
    int64_t end_x = x0 + (int64_t)col * fonts.cell;
    /* The caret at the row's end: only on the line's last row (on a
     * wrapped row that position is the next row's start). */
    if (pos >= r->end && pos == doc->caret && caret_x < 0 && r->last)
        caret_x = end_x;
    /* A selected line break shows as a narrow block after the line. */
    if (pos >= r->end && r->last && r->end < doc_length(doc) && r->end >= sel_a &&
        r->end < sel_b && end_x < right)
        gfx_fill_rect(s, gfx_rect_make((int32_t)end_x, y, fonts.cell / 2 + 1, h), sel_color);
    /* A wrapped row: a faint mark at the right that the line goes on. */
    if (v->wrap && !r->last && pos >= r->end)
        gfx_fill_rect(s, gfx_rect_make(v->text.x + v->text.w - 4, y + h / 2 - 1, 3, 2),
                      COLOR_WRAP_MARK);
    /* The caret: a 2-pixel bar (1 pixel is easy to lose on a big screen),
     * as tall as the letters with a little to spare. */
    if (v->focused && caret_x >= 0 && caret_x < right)
        gfx_fill_rect(s, gfx_rect_make((int32_t)caret_x, y + 1, 2, h - 2), COLOR_TEXT);
}

void view_paint_text(struct view *v, const struct document *doc, struct gfx_rect clip)
{
    struct gfx_surface *s = v->surface;
    clip = gfx_rect_intersect(clip, v->text);
    if (gfx_rect_empty(clip))
        return;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, clip);
    gfx_fill_rect(s, clip, COLOR_PAPER);
    int32_t h = line_height();
    int32_t first_row = (clip.y - v->text.y) / h;
    int32_t last_row = (clip.y + clip.h - 1 - v->text.y) / h;
    int n = visible_rows(v, doc, last_row + 1);
    if (n > first_row) {
        size_t from = vrows[first_row].start, to = vrows[n - 1].end;
        find_matches(v, doc, from > FIND_MAX ? from - FIND_MAX : 0, to + 1);
    }
    for (int32_t row = first_row; row <= last_row && row < n; row++)
        paint_row(v, doc, &vrows[row], v->text.y + row * h, clip);
    match_count = 0;
    s->clip = saved;
}

void view_paint_scrollbars(struct view *v)
{
    /* The slim bars have no track of their own: they sit on the paper. */
    struct look_scrollbar *bars[2] = { &v->vbar, &v->hbar };
    for (int i = 0; i < 2; i++)
        if (!gfx_rect_empty(bars[i]->rect)) {
            gfx_fill_rect(v->surface, bars[i]->rect, COLOR_PAPER);
            look_scrollbar_draw(v->surface, bars[i]);
        }
    if (!gfx_rect_empty(v->corner))
        gfx_fill_rect(v->surface, v->corner, COLOR_PAPER);
}
