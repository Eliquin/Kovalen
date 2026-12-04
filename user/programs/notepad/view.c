/*
 * view.c - the editing area: where things go, what is visible, and
 * painting the text with its selection and caret.
 *
 * GEOMETRY
 * The text is drawn on a grid: every character is one CELL wide
 * (fonts.cell pixels - the document font is monospaced) and one line
 * high. So "which character is under the mouse" and "where does the caret
 * go" are divisions, not text measurements, and a line's pixel width is
 * its column count times the cell width. A tab spans to the next multiple
 * of TAB_WIDTH columns.
 *
 *     +------------------------------------------+
 *     | menu bar                                  |
 *     +--------------------------------------+---+
 *     | text  (top_line, scroll_x)           | v |
 *     |                                      | b |
 *     +--------------------------------------+---+
 *     | horizontal scrollbar                 |   |  <- corner
 *     +--------------------------------------+---+
 *     | status bar                               |
 *     +------------------------------------------+
 *
 * DAMAGE
 * Nothing is painted directly in response to input. Code that changes
 * something calls view_damage*() with the area that must change; the main
 * loop then repaints exactly those rectangles (in z-order: text, bars,
 * menus, dialog) and presents only them. Typing a letter repaints one
 * line and the status bar - a few thousand pixels, not the whole window.
 */
#include "notepad.h"

/* --------------------------------------------------------------- layout -- */

/* A row: the font's line plus LINE_GAP (main() sets fonts.line). */
static int32_t line_height(void)
{
    return fonts.line;
}

/* Pixels needed to show the widest line, plus room for the caret after it. */
static int64_t content_width(const struct document *doc)
{
    return TEXT_PAD_X + ((int64_t)doc->widest + 2) * fonts.cell;
}

void view_layout(struct view *v, const struct document *doc)
{
    int32_t w = v->width, h = v->height;
    v->menu_bar = gfx_rect_make(0, 0, w, MENU_BAR_H);
    v->status = gfx_rect_make(0, h - STATUS_H, w, STATUS_H);
    int32_t top = MENU_BAR_H, bottom = h - STATUS_H;
    if (bottom < top)
        bottom = top;
    int32_t area_h = bottom - top;

    /* Which scrollbars are needed? Each one takes room from the other
     * direction, so decide twice: showing the vertical bar can make the
     * lines too wide, and the horizontal bar can make too few rows fit. */
    int64_t lines = (int64_t)tb_lines(&doc->text);
    bool need_v = false, need_h = false;
    for (int pass = 0; pass < 2; pass++) {
        int32_t text_w = w - (need_v ? SCROLLBAR_SIZE : 0);
        int32_t text_h = area_h - (need_h ? SCROLLBAR_SIZE : 0);
        need_h = content_width(doc) > text_w && area_h > 2 * SCROLLBAR_SIZE;
        need_v = lines > text_h / line_height() && w > 2 * SCROLLBAR_SIZE;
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
    v->vbar.total = lines;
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
    int64_t max_top = lines - v->rows;
    if ((int64_t)v->top_line > max_top)
        v->top_line = max_top > 0 ? (size_t)max_top : 0;
    int64_t max_x = content_width(doc) - text_w;
    if (v->scroll_x > max_x)
        v->scroll_x = max_x > 0 ? max_x : 0;
    if (v->scroll_x < 0)
        v->scroll_x = 0;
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
    if (last < v->top_line || first >= v->top_line + (size_t)v->rows + 1)
        return;
    if (first < v->top_line)
        first = v->top_line;
    size_t end = v->top_line + (size_t)v->rows + 1;
    if (last >= end)
        last = end - 1;
    int32_t y0 = v->text.y + (int32_t)(first - v->top_line) * line_height();
    int32_t y1 = v->text.y + (int32_t)(last - v->top_line + 1) * line_height();
    struct gfx_rect r = gfx_rect_make(v->text.x, y0, v->text.w, y1 - y0);
    view_damage(v, gfx_rect_intersect(r, v->text));
}

/* ------------------------------------------------------------- scrolling -- */

void view_scroll_to(struct view *v, const struct document *doc, int64_t top, int64_t x)
{
    int64_t lines = (int64_t)tb_lines(&doc->text);
    int64_t max_top = lines - v->rows;
    if (top > max_top) top = max_top;
    if (top < 0) top = 0;
    int64_t max_x = content_width(doc) - v->text.w;
    if (x > max_x) x = max_x;
    if (x < 0) x = 0;
    if ((size_t)top == v->top_line && x == v->scroll_x)
        return;
    v->top_line = (size_t)top;
    v->scroll_x = x;
    v->vbar.position = top;
    v->hbar.position = x;
    view_damage(v, v->text);
    view_damage(v, v->vbar.rect);
    view_damage(v, v->hbar.rect);
}

bool view_reveal_caret(struct view *v, const struct document *doc)
{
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
    size_t old_top = v->top_line;
    int64_t old_x = v->scroll_x;
    view_scroll_to(v, doc, top, x);
    return old_top != v->top_line || old_x != v->scroll_x;
}

size_t view_pos_at(const struct view *v, const struct document *doc, int32_t x, int32_t y)
{
    int64_t dy = (int64_t)y - v->text.y;
    int64_t row = dy >= 0 ? dy / line_height() : -((-dy + line_height() - 1) / line_height());
    int64_t line = (int64_t)v->top_line + row;
    int64_t last = (int64_t)tb_lines(&doc->text) - 1;
    if (line < 0)
        return 0;                           /* above the first line: its start */
    if (line > last)
        return doc_length(doc);             /* below the last: the very end */
    /* The nearest character edge: round to the closest column. */
    int64_t px = (int64_t)x - v->text.x - TEXT_PAD_X + v->scroll_x;
    int64_t column = px <= 0 ? 0 : (px + fonts.cell / 2) / fonts.cell;
    return doc_pos_at_column(doc, (size_t)line, (size_t)column, true);
}

/* ------------------------------------------------------------- painting -- */

/* A control character, drawn as a small hollow box so it can be seen. */
static void draw_control(struct gfx_surface *s, int32_t x, int32_t y, uint32_t color)
{
    int32_t h = line_height();
    gfx_draw_rect(s, gfx_rect_make(x + 1, y + h / 4, fonts.cell - 2, h / 2), 1, color);
}

/* Paint one line of the document at row y. */
static void paint_line(struct view *v, const struct document *doc, size_t line, int32_t y,
                       struct gfx_rect clip)
{
    struct gfx_surface *s = v->surface;
    const struct text_buffer *tb = &doc->text;
    int32_t h = line_height();
    size_t start = tb_line_start(tb, line), end = tb_line_end(tb, line);
    size_t sel_a = doc_sel_start(doc), sel_b = doc_sel_end(doc);
    uint32_t sel_color = v->focused ? COLOR_SELECTION : COLOR_SELECTION_DIM;
    uint32_t sel_text = COLOR_TEXT;     /* the selection is see-through */
    int32_t text_y = y + (h - fonts.text->line_height) / 2;     /* the letters, centred */
    int64_t x0 = (int64_t)v->text.x + TEXT_PAD_X - v->scroll_x;
    int64_t right = (int64_t)clip.x + clip.w;
    int64_t caret_x = -1;

    size_t pos = start, col = 0;
    while (pos < end) {
        int64_t x = x0 + (int64_t)col * fonts.cell;
        if (x >= right)
            break;                          /* the rest is off to the right */
        size_t size;
        uint32_t c;
        /* ASCII without a gap check per byte would be faster still, but
         * tb_char is a couple of comparisons: cheap enough for a screen. */
        c = tb_char(tb, pos, &size);
        if (size == 0)
            break;
        size_t width = c == '\t' ? TAB_WIDTH - col % TAB_WIDTH : 1;
        if (pos == doc->caret)
            caret_x = x;
        int64_t x_end = x + (int64_t)width * fonts.cell;
        if (x_end > clip.x) {
            bool selected = pos >= sel_a && pos < sel_b;
            int32_t xi = (int32_t)x;
            if (selected)
                gfx_fill_rect(s, gfx_rect_make(xi, y, (int32_t)width * fonts.cell, h), sel_color);
            uint32_t color = selected ? sel_text : COLOR_TEXT;
            if (c == '\t' || c == ' ') {
                /* blank */
            } else if (c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0)) {
                draw_control(s, xi, y, selected ? sel_text : COLOR_CONTROL_CHAR);
            } else {
                char bytes[4];
                size_t n = gfx_utf8_encode(c, bytes);
                gfx_draw_text_n(s, fonts.text, xi, text_y, bytes, n, color);
            }
        }
        col += width;
        pos += size;
    }
    if (pos == doc->caret && caret_x < 0)
        caret_x = x0 + (int64_t)col * fonts.cell;
    /* A selected line break shows as a narrow block after the line. */
    if (pos == end && end < doc_length(doc) && end >= sel_a && end < sel_b) {
        int64_t x = x0 + (int64_t)col * fonts.cell;
        if (x < right)
            gfx_fill_rect(s, gfx_rect_make((int32_t)x, y, fonts.cell / 2 + 1, h), sel_color);
    }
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
    size_t lines = tb_lines(&doc->text);
    for (int32_t row = first_row; row <= last_row; row++) {
        size_t line = v->top_line + (size_t)row;
        if (line >= lines)
            break;
        paint_line(v, doc, line, v->text.y + row * h, clip);
    }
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
