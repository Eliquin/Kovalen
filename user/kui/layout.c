/*
 * layout.c - where every element of a frame goes (kui.h: rows, columns,
 * stacks, grids, scroll areas; fit, fixed and grow; padding, gaps,
 * alignment, minimum and maximum sizes).
 *
 * Widths are settled before heights, because a wrapped paragraph's height
 * depends on the width it is given (the order Clay and Flutter use):
 *
 *   1  widths the content asks for       backwards (children first)
 *   2  widths handed down                forwards (parents first)
 *   3  heights the content asks for      backwards, wrapping text at its width
 *   4  heights handed down               forwards
 *   5  (scroll areas: their content's height, in pass 4)
 *   6  places, clips and what is visible forwards; scroll offsets applied
 *
 * Each pass is one walk over the array, so a frame costs O(elements)
 * plus measuring text once. Sizes are clamped to KUI_PX_LIMIT and sums
 * are 64-bit, so no description - however wrong - overflows.
 *
 * Main axis: the direction a container lines its children up in (a row's
 * is x, a column's and a scroll area's y). The other is the cross axis.
 * On the main axis, GROW children share what fit and fixed children
 * leave, by weight; on the cross axis, GROW fills the container and FIT
 * takes its content's size, but never more than the container has.
 */
#include "kui/internal.h"
#include "gfx/font.h"

static int32_t clamp_px(int64_t v)
{
    return v < 0 ? 0 : v > KUI_PX_LIMIT ? KUI_PX_LIMIT : (int32_t)v;
}

/* A size kept within an element's minimum and maximum (points). */
static int32_t limit(const struct kui_ui *ui, int64_t v, uint16_t min, uint16_t max)
{
    int32_t px = clamp_px(v);
    if (max != 0 && px > kui__px(ui, max))
        px = kui__px(ui, max);
    if (px < kui__px(ui, min))
        px = kui__px(ui, min);
    return px;
}

static int32_t pad_x(const struct kui_ui *ui, const struct kui_node *n)
{
    return kui__px(ui, n->p.pad.left) + kui__px(ui, n->p.pad.right);
}

static int32_t pad_y(const struct kui_ui *ui, const struct kui_node *n)
{
    return kui__px(ui, n->p.pad.top) + kui__px(ui, n->p.pad.bottom);
}

static int64_t gaps(const struct kui_ui *ui, const struct kui_node *n, uint32_t count)
{
    return count > 1 ? (int64_t)kui__px(ui, n->p.gap) * (count - 1) : 0;
}

static uint32_t grid_columns(const struct kui_node *n)
{
    if (n->kind == KUI_CALENDAR)
        return 7;                       /* a week across */
    return n->p.columns > 1 ? n->p.columns : 1;
}

#define KUI_LIST_LIMIT (1 << 30)        /* a list's content and scroll, pixels */

static int64_t clamp_list(int64_t v)
{
    return v < 0 ? 0 : v > KUI_LIST_LIMIT ? KUI_LIST_LIMIT : v;
}

/* Rows of items a list has (tiles: as many across as fit). */
static uint32_t list_rows(const struct kui_node *n)
{
    uint32_t cols = n->list_cols > 0 ? n->list_cols : 1;
    return n->p.count / cols + (n->p.count % cols != 0);
}

/* All of list n's rows, the .gap between them (none after the last). */
static int64_t list_height(const struct kui_ui *ui, const struct kui_node *n)
{
    uint32_t rows = list_rows(n);
    return rows == 0 ? 0 : (int64_t)rows * kui__item_step(ui, n) - kui__px(ui, n->p.gap);
}

/* A fixed length: points, or the theme's size token (take_props and the
 * template check keep the token in range). */
static int32_t fixed(const struct kui_ui *ui, struct kui_length len)
{
    if (len.mode == KUI_SIZE_TOKEN)
        return kui__px(ui, ui->theme.size[len.value < KUI_SIZE_COUNT ? len.value : 0]);
    return kui__px(ui, len.value);
}

/* The widest line of text ('\n' starts a line). */
static int32_t text_width(const struct gfx_font *f, const char *text, size_t length)
{
    int32_t widest = 0;
    size_t start = 0;
    for (size_t i = 0; i <= length; i++)
        if (i == length || text[i] == '\n') {
            int32_t w = gfx_text_width_n(f, text + start, i - start);
            if (w > widest)
                widest = w;
            start = i + 1;
        }
    return widest;
}

/* ------------------------------------------------------- the widths -- */

static int32_t natural_width(const struct kui_ui *ui, const struct kui_node *n)
{
    int64_t w = 0;
    switch (n->kind) {
    case KUI_TEXT:
        w = text_width(kui__font(ui, n), kui__text(ui, n), n->text_len);
        break;
    case KUI_IMAGE:                 /* its pixels, as points */
        if (n->p.image != NULL && n->p.image->width > 0)
            w = kui__px(ui, n->p.image->width);
        break;
    case KUI_CUSTOM:
    case KUI_BOX:
    case KUI_MARK:
        break;
    case KUI_ROW:
    case KUI_ITEM:
    case KUI_CELL:
    case KUI_SHAREBAR:
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
            w += ui->nodes[c].nat_w;
        w += gaps(ui, n, n->children);
        break;
    case KUI_GRID:
    case KUI_CALENDAR: {
        int64_t cell = 0;
        uint32_t columns = grid_columns(n);
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
            if (ui->nodes[c].nat_w > cell)
                cell = ui->nodes[c].nat_w;
        uint32_t used = n->children < columns ? n->children : columns;
        w = cell * used + gaps(ui, n, used);
        break;
    }
    default:                            /* column, scroll, stack: the widest */
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
            if (ui->nodes[c].nat_w > w)
                w = ui->nodes[c].nat_w;
        break;
    }
    if (n->kind != KUI_CUSTOM && n->kind != KUI_MARK)     /* text has padding too */
        w += pad_x(ui, n);
    if (n->p.width.mode == KUI_SIZE_FIXED || n->p.width.mode == KUI_SIZE_TOKEN)
        w = fixed(ui, n->p.width);
    return limit(ui, w, n->p.min_width, n->p.max_width);
}

static int32_t natural_height(const struct kui_ui *ui, const struct kui_node *n)
{
    int64_t h = 0;
    switch (n->kind) {
    case KUI_TEXT: {
        const struct gfx_font *f = kui__font(ui, n);
        h = (n->p.flags & KUI_WRAP) && n->text_len > 0
            ? gfx_text_wrapped_height_n(f, kui__text(ui, n), n->text_len,
                                        n->r.w - pad_x(ui, n) > 0 ? n->r.w - pad_x(ui, n) : 1)
            : f->line_height;
        break;
    }
    case KUI_IMAGE:
        if (n->p.image != NULL && n->p.image->height > 0)
            h = kui__px(ui, n->p.image->height);
        break;
    case KUI_CUSTOM:
    case KUI_BOX:
    case KUI_MARK:
        break;
    case KUI_COLUMN:
    case KUI_LAYER:                     /* a pop-up's items go down, like a column */
    case KUI_SCROLL:
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
            h += ui->nodes[c].nat_h;
        h += gaps(ui, n, n->children);
        break;
    case KUI_LIST:                      /* all its items, described or not */
        h = list_height(ui, n);
        break;
    case KUI_GRID:
    case KUI_CALENDAR: {
        uint32_t columns = grid_columns(n), at = 0, rows = 0;
        int64_t row = 0;
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
            if (ui->nodes[c].nat_h > row)
                row = ui->nodes[c].nat_h;
            if (++at == columns || ui->nodes[c].next == KUI_NONE) {
                h += row;
                rows++;
                row = 0;
                at = 0;
            }
        }
        h += gaps(ui, n, rows);
        break;
    }
    default:                            /* row, stack: the tallest */
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
            if (ui->nodes[c].nat_h > h)
                h = ui->nodes[c].nat_h;
        break;
    }
    if (n->kind != KUI_CUSTOM && n->kind != KUI_MARK)
        h += pad_y(ui, n);
    if (n->p.height.mode == KUI_SIZE_FIXED || n->p.height.mode == KUI_SIZE_TOKEN)
        h = fixed(ui, n->p.height);
    if (kui__bar_hosted(ui, n))
        return 0;                       /* Kovalen Look: the panel shows it */
    return limit(ui, h, n->p.min_height, n->p.max_height);
}

/* Share `space` among the GROW children on the main axis (x when
 * `horizontal`), by weight, within each one's limits: a child its limit
 * stops is set to the limit and the rest is shared again among the
 * others (at most once per child). Other children keep their natural size
 * (set before this is called). */
static void share(struct kui_ui *ui, struct kui_node *n, int64_t space, bool horizontal)
{
    /* grown children that have been settled are marked by a size >= 0 in
     * their rectangle; others are -1 while sharing */
    for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
        struct kui_node *k = &ui->nodes[c];
        const struct kui_length *len = horizontal ? &k->p.width : &k->p.height;
        if (len->mode == KUI_SIZE_GROW) {
            if (horizontal)
                k->r.w = -1;
            else
                k->r.h = -1;
        } else {
            space -= horizontal ? k->r.w : k->r.h;
        }
    }
    for (uint32_t round = 0; round <= n->children; round++) {
        int64_t weights = 0;
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
            struct kui_node *k = &ui->nodes[c];
            if ((horizontal ? k->r.w : k->r.h) == -1) {
                const struct kui_length *len = horizontal ? &k->p.width : &k->p.height;
                weights += len->value != 0 ? len->value : 1;
            }
        }
        if (weights == 0)
            return;
        bool stopped = false;
        int64_t left = space > 0 ? space : 0;
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
            struct kui_node *k = &ui->nodes[c];
            int32_t *size = horizontal ? &k->r.w : &k->r.h;
            if (*size != -1)
                continue;
            const struct kui_length *len = horizontal ? &k->p.width : &k->p.height;
            int64_t want = left * (len->value != 0 ? len->value : 1) / weights;
            int32_t got = horizontal ? limit(ui, want, k->p.min_width, k->p.max_width)
                                     : limit(ui, want, k->p.min_height, k->p.max_height);
            if (got != want) {          /* a limit decided: settle it, share again */
                *size = got;
                space -= got;
                stopped = true;
            }
        }
        if (stopped)
            continue;
        /* nobody stopped: hand out the shares. Each child's far EDGE is
         * worked out (the space times the weight so far, over all the
         * weights) and its size is the step from the last edge, so the
         * pixels the division leaves are spread one at a time along the
         * row rather than all given to the last child (TK4: today's apps
         * place their grids so, and their pictures are the reference) */
        int64_t before = 0, edge = 0;
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
            struct kui_node *k = &ui->nodes[c];
            int32_t *size = horizontal ? &k->r.w : &k->r.h;
            if (*size != -1)
                continue;
            const struct kui_length *len = horizontal ? &k->p.width : &k->p.height;
            before += len->value != 0 ? len->value : 1;
            int64_t next = left * before / weights;
            int64_t got = next - edge;
            edge = next;
            *size = horizontal ? limit(ui, clamp_px(got), k->p.min_width, k->p.max_width)
                               : limit(ui, clamp_px(got), k->p.min_height, k->p.max_height);
        }
        return;
    }
}

/* A share bar's shares across `inner` pixels (kui.h KUI_SHAREBAR): each
 * as wide as its share, but at least the minimum; those the minimum
 * stops keep it and the rest share what is left, again, until none
 * changes (at most once per share, as each round settles one more). If
 * the minimums alone don't fit, all are equal. The pixels rounding leaves
 * go to the widest, so the shares fill the bar exactly. This is Disks'
 * map (TK4c moved it here), pixel for pixel. A share settled at the
 * minimum is marked by a height of -2 while this runs (heights come in a
 * later pass, which sets every share's). */
static void share_widths(struct kui_ui *ui, struct kui_node *n, int32_t inner)
{
    uint32_t count = 0;
    for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
        count++;                        /* (anything else in it counts as a share of 1) */
    if (count == 0)
        return;
    int64_t avail = (int64_t)inner - gaps(ui, n, count);
    if (avail < 0)
        avail = 0;                      /* a bar too narrow for its gaps: shares of 0 */
    int64_t min_w = kui__px(ui, n->p.item_width != 0 ? n->p.item_width : 46);
    if (min_w * (int64_t)count > avail) {
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
            ui->nodes[c].r.w = clamp_px(avail / (int64_t)count);
    } else {
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
            ui->nodes[c].r.h = 0;
        for (uint32_t round = 0; round <= count; round++) {
            /* size * space must fit 64 bits: every size is shifted right
             * by one amount, so that the shifted total stays below 2^43
             * (space is below 2^20 pixels) and the shares keep their
             * proportions; a share that shifts to 0 gets the minimum */
            uint64_t biggest = 0;
            uint32_t open = 0;
            int64_t space = avail;
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
                if (ui->nodes[c].r.h == -2) {
                    space -= min_w;     /* settled at the minimum */
                    continue;
                }
                uint64_t size = ui->nodes[c].p.share > 0 ? ui->nodes[c].p.share : 1;
                biggest = size > biggest ? size : biggest;
                open++;
            }
            if (open == 0)
                break;
            unsigned shift = 0;
            while ((biggest >> shift) > (1ull << 43) / open)
                shift++;
            uint64_t total = 0;
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
                if (ui->nodes[c].r.h != -2)
                    total += (ui->nodes[c].p.share > 0 ? ui->nodes[c].p.share : 1) >> shift;
            bool changed = false;
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
                struct kui_node *k = &ui->nodes[c];
                if (k->r.h == -2)
                    continue;
                uint64_t size = (k->p.share > 0 ? k->p.share : 1) >> shift;
                int64_t w = total > 0
                    ? (int64_t)(size * (uint64_t)(space > 0 ? space : 0) / total) : 0;
                k->r.w = clamp_px(w);
                if (w < min_w) {
                    k->r.w = (int32_t)min_w;
                    k->r.h = -2;        /* settled */
                    changed = true;
                }
            }
            if (!changed)
                break;
        }
    }
    int64_t used = 0;
    struct kui_node *widest = &ui->nodes[n->first];
    for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
        used += ui->nodes[c].r.w;
        if (ui->nodes[c].r.w > widest->r.w)
            widest = &ui->nodes[c];
    }
    widest->r.w = clamp_px(widest->r.w + avail - used);
}

/* The cross-axis (or stack/grid cell) size of child k in `room` pixels. */
static int32_t cross(const struct kui_ui *ui, const struct kui_node *k, int32_t room,
                     bool horizontal)
{
    const struct kui_length *len = horizontal ? &k->p.width : &k->p.height;
    int32_t natural = horizontal ? k->nat_w : k->nat_h;
    if (len->mode == KUI_SIZE_GROW)
        return horizontal ? limit(ui, room, k->p.min_width, k->p.max_width)
                          : limit(ui, room, k->p.min_height, k->p.max_height);
    if (len->mode == KUI_SIZE_FIXED)
        return natural;                 /* a token size shrinks like FIT */
    if (natural <= room)
        return natural;
    return horizontal ? limit(ui, room, k->p.min_width, k->p.max_width)
                      : limit(ui, room, k->p.min_height, k->p.max_height);
}

static int32_t grid_cell(const struct kui_ui *ui, const struct kui_node *n, int32_t inner)
{
    uint32_t columns = grid_columns(n);
    int64_t cell = ((int64_t)inner - (int64_t)kui__px(ui, n->p.gap) * (columns - 1)) / columns;
    return clamp_px(cell);
}

/* How far along its range the value of part n's control is, of `room`
 * pixels (a progress bar's fill, a slider's knob). */
static int32_t along(const struct kui_ui *ui, const struct kui_node *n, int32_t room)
{
    if (n->owner == KUI_NONE || room <= 0)
        return 0;
    const struct kui_props *c = &ui->nodes[n->owner].p;
    int64_t span = (int64_t)c->max - c->min, at = (int64_t)c->value - c->min;
    if (span == 0)
        return 0;
    if (span < 0) {
        span = -span;
        at = -at;
    }
    at = at < 0 ? 0 : at > span ? span : at;
    return (int32_t)((int64_t)room * at / span);
}

static void hand_down_widths(struct kui_ui *ui)
{
    for (uint32_t i = 0; i < ui->node_count; i++) {
        struct kui_node *n = &ui->nodes[i];
        if (n->first == KUI_NONE && n->kind != KUI_LIST)   /* a list: its columns */
            continue;
        int32_t inner = clamp_px((int64_t)n->r.w - pad_x(ui, n));
        if (n->kind == KUI_SHAREBAR) {
            share_widths(ui, n, inner);
        } else if (kui__as_row(n->kind)) {
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
                ui->nodes[c].r.w = ui->nodes[c].nat_w;
            share(ui, n, (int64_t)inner - gaps(ui, n, n->children), true);
        } else if (n->kind == KUI_LIST) {
            /* rows as wide as the list; tiles their own width, as many
             * across as fit (kui_list_open asks for that many) */
            int32_t w = n->p.variant == KUI_LIST_TILES ? kui__item_w(ui, n) : inner;
            int32_t step = kui__tile_step(ui, n), gap = kui__px(ui, n->p.gap);
            n->list_cols = n->p.variant == KUI_LIST_TILES && step > 0 && (inner + gap) / step > 1
                         ? (uint32_t)((inner + gap) / step) : 1;
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
                ui->nodes[c].r.w = w;
        } else {
            int32_t room = n->kind == KUI_GRID || n->kind == KUI_CALENDAR ? grid_cell(ui, n, inner)
                                                                          : inner;
            /* a menu's or a drop-down list's items span it (it is as wide as
             * its widest): the hover band is one width, and a submenu opens
             * at the menu's edge, not over it */
            bool span = n->kind == KUI_LAYER && (n->p.variant == KUI_LAYER_MENU ||
                                                 n->p.variant == KUI_LAYER_LIST);
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
                struct kui_node *k = &ui->nodes[c];
                k->r.w = span && k->p.width.mode == KUI_SIZE_FIT
                       ? limit(ui, room, k->p.min_width, k->p.max_width)
                       : cross(ui, k, room, true);
            }
        }
        /* a part as wide as its control's value */
        for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
            if (ui->nodes[c].part != NULL && ui->nodes[c].part->fill == KUI_FILL_VALUE)
                ui->nodes[c].r.w = along(ui, &ui->nodes[c], inner);
        /* a control's template fills the control: its parts' sizes are
         * the natural size, but a width the program gives wins (a 130-
         * point date box, not the text box's 200) */
        if (kui__is_control(n->kind) && n->first != KUI_NONE && ui->nodes[n->first].part != NULL)
            ui->nodes[n->first].r.w = inner;
    }
}

/* ------------------------------------------------------ the heights -- */

static void hand_down_heights(struct kui_ui *ui)
{
    for (uint32_t i = 0; i < ui->node_count; i++) {
        struct kui_node *n = &ui->nodes[i];
        if (n->first == KUI_NONE && n->kind != KUI_LIST) {    /* a list: its content */
            n->content_h = 0;
            continue;
        }
        int32_t inner = clamp_px((int64_t)n->r.h - pad_y(ui, n));
        switch (n->kind) {
        case KUI_COLUMN:
        case KUI_LAYER:
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
                ui->nodes[c].r.h = ui->nodes[c].nat_h;
            share(ui, n, (int64_t)inner - gaps(ui, n, n->children), false);
            break;
        case KUI_LIST:
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
                ui->nodes[c].r.h = kui__item_h(ui, n);
            /* millions of rows: past KUI_PX_LIMIT, up to 2^30 pixels (only
             * the items in sight are ever placed, near the viewport) */
            n->content_h = (int32_t)clamp_list(list_height(ui, n) + pad_y(ui, n));
            break;
        case KUI_SCROLL: {
            /* the content is as tall as it is: GROW means nothing here */
            int64_t total = gaps(ui, n, n->children) + pad_y(ui, n);
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next) {
                ui->nodes[c].r.h = ui->nodes[c].nat_h;
                total += ui->nodes[c].nat_h;
            }
            n->content_h = clamp_px(total);
            break;
        }
        case KUI_GRID:
        case KUI_CALENDAR: {
            /* each row as tall as its tallest; GROW fills the row */
            uint32_t columns = grid_columns(n);
            int32_t row_start = n->first;
            while (row_start != KUI_NONE) {
                int32_t row = 0, c = row_start;
                for (uint32_t k = 0; k < columns && c != KUI_NONE; k++, c = ui->nodes[c].next)
                    if (ui->nodes[c].nat_h > row)
                        row = ui->nodes[c].nat_h;
                c = row_start;
                for (uint32_t k = 0; k < columns && c != KUI_NONE; k++, c = ui->nodes[c].next)
                    ui->nodes[c].r.h = cross(ui, &ui->nodes[c], row, false);
                row_start = c;
            }
            break;
        }
        case KUI_SHAREBAR:              /* every share as tall as the bar */
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
                ui->nodes[c].r.h = inner;
            break;
        default:                        /* row, stack */
            for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
                ui->nodes[c].r.h = cross(ui, &ui->nodes[c], inner, false);
            break;
        }
        /* a control's template fills the control (as for widths) */
        if (kui__is_control(n->kind) && n->first != KUI_NONE && ui->nodes[n->first].part != NULL)
            ui->nodes[n->first].r.h = inner;
    }
}

/* ------------------------------------------------------- the places -- */

static int32_t aligned(int32_t start, int32_t room, int32_t size, uint8_t align)
{
    int64_t left = (int64_t)room - size;
    if (left <= 0 || align == KUI_START)
        return start;
    return (int32_t)(start + (align == KUI_CENTER ? left / 2 : left));
}

static int32_t offset(int64_t v)
{
    const int64_t far = (int64_t)KUI_PX_LIMIT * 4;
    return (int32_t)(v < -far ? -far : v > far ? far : v);
}

/* Place node i's children inside it (its own rectangle and clip are set). */
static void place_children(struct kui_ui *ui, uint32_t i)
{
    struct kui_node *n = &ui->nodes[i];
    if (n->first == KUI_NONE && n->kind != KUI_LIST)   /* a list: its scroll */
        return;
    int32_t x0 = offset((int64_t)n->r.x + kui__px(ui, n->p.pad.left));
    int32_t y0 = offset((int64_t)n->r.y + kui__px(ui, n->p.pad.top));
    int32_t inner_w = clamp_px((int64_t)n->r.w - pad_x(ui, n));
    int32_t inner_h = clamp_px((int64_t)n->r.h - pad_y(ui, n));
    int32_t gap = kui__px(ui, n->p.gap);
    struct gfx_rect clip = n->clip;
    int64_t list_y0 = y0;
    if (kui__scrolls(n->kind) || (n->p.flags & KUI_CLIP) || n->kind == KUI_SHARE)
        clip = gfx_rect_intersect(clip, n->r);      /* a share's content: cut at its edge */

    if (kui__scrolls(n->kind)) {
        struct kui_record *r = kui__record(ui, n);
        r->view_w = inner_w;        /* for the next frame's kui_list_open */
        r->view_h = inner_h;
        int64_t most = (int64_t)n->content_h - n->r.h;
        r->scroll_max = most <= 0 ? 0 : n->kind == KUI_LIST ? (int32_t)clamp_list(most)
                                                            : clamp_px(most);
        if (r->scroll_y > r->scroll_max)
            r->scroll_y = r->scroll_max;
        if (r->scroll_y < 0)
            r->scroll_y = 0;
        list_y0 = (int64_t)y0 - r->scroll_y;    /* unclamped: items far down */
        y0 = offset((int64_t)y0 - r->scroll_y);
    }

    int64_t used = gaps(ui, n, n->children);
    for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next)
        used += kui__as_row(n->kind) ? ui->nodes[c].r.w : ui->nodes[c].r.h;
    int32_t used_px = clamp_px(used);
    int64_t at;
    if (kui__as_row(n->kind))
        at = aligned(x0, inner_w, used_px, n->p.align_x);
    else if (n->kind == KUI_COLUMN || n->kind == KUI_LAYER)
        at = aligned(y0, inner_h, used_px, n->p.align_y);
    else
        at = y0;

    uint32_t columns = grid_columns(n), column = 0, seq = 0;
    int32_t cell = grid_cell(ui, n, inner_w), row_h = 0;
    for (int32_t c = n->first; c != KUI_NONE; c = ui->nodes[c].next, seq++) {
        struct kui_node *k = &ui->nodes[c];
        switch (n->kind) {
        case KUI_LIST: {
            /* the seq-th item described is item list_first + seq: at its
             * row (and column) of the whole list, not after the others */
            uint64_t cols = n->list_cols > 0 ? n->list_cols : 1;
            uint64_t index = (uint64_t)n->list_first + seq;
            int64_t ih = kui__item_step(ui, n);
            int64_t iw = n->p.variant == KUI_LIST_TILES ? kui__tile_step(ui, n) : inner_w;
            k->r.y = offset(list_y0 + (int64_t)(index / cols) * ih);
            k->r.x = offset((int64_t)x0 + (int64_t)(index % cols) * iw);
            break;
        }
        case KUI_ROW:
        case KUI_ITEM:
        case KUI_CELL:
        case KUI_SHAREBAR:
            k->r.x = offset(at);
            k->r.y = aligned(y0, inner_h, k->r.h, n->p.align_y);
            at += (int64_t)k->r.w + gap;
            break;
        case KUI_COLUMN:
        case KUI_LAYER:
        case KUI_SCROLL:
            k->r.y = offset(at);
            k->r.x = aligned(x0, inner_w, k->r.w, n->p.align_x);
            at += (int64_t)k->r.h + gap;
            break;
        case KUI_GRID:
        case KUI_CALENDAR: {
            int64_t cx = x0 + (int64_t)column * ((int64_t)cell + gap);
            k->r.x = aligned(offset(cx), cell, k->r.w, n->p.align_x);
            k->r.y = offset(at);
            if (k->r.h > row_h)
                row_h = k->r.h;
            if (++column == columns) {
                column = 0;
                at += (int64_t)row_h + gap;
                row_h = 0;
            }
            break;
        }
        default:                    /* stack */
            k->r.x = aligned(x0, inner_w, k->r.w, n->p.align_x);
            k->r.y = aligned(y0, inner_h, k->r.h, n->p.align_y);
            break;
        }
        if (k->part != NULL && k->part->fill == KUI_FILL_POSITION)   /* a knob */
            k->r.x = offset((int64_t)x0 + along(ui, k, clamp_px((int64_t)inner_w - k->r.w)));
        k->clip = clip;
        k->vis = gfx_rect_intersect(k->r, clip);
    }
}

/* Where layer l goes: by its anchor (or the pointer, or the middle), then
 * moved to stay inside the window. */
static void place_layer(struct kui_ui *ui, int32_t l)
{
    struct kui_node *n = &ui->nodes[l];
    int32_t W = ui->width, H = ui->height, w = n->r.w, h = n->r.h;
    struct gfx_rect a = gfx_rect_make(0, 0, 0, 0);
    int32_t anchor = kui__node_of(ui, n->p.anchor);
    if (anchor != KUI_NONE)
        a = ui->nodes[anchor].r;
    /* Kovalen Look: a title shown in the panel - its menu hangs from the
     * window's top, under the title there */
    int32_t on_panel = kui__bar_index(ui, anchor);
    if (on_panel >= 0)
        a = gfx_rect_make(ui->hosted_x[on_panel], ui->hosted_y, 0, 0);
    int64_t x = 0, y = 0;
    switch (n->p.placement) {
    case KUI_PLACE_ABOVE:                   /* above; below if there is no room */
        x = a.x;
        y = (int64_t)a.y - h;
        if (y < 0 && (int64_t)a.y + a.h + h <= H)
            y = (int64_t)a.y + a.h;
        break;
    case KUI_PLACE_RIGHT:                   /* a submenu: beside, its first item level */
        x = (int64_t)a.x + a.w;
        y = (int64_t)a.y - kui__px(ui, n->p.pad.top);
        if (x + w > W)
            x = (int64_t)a.x - w;           /* no room: on the other side */
        break;
    case KUI_PLACE_OVER:
        x = a.x;
        y = a.y;
        break;
    case KUI_PLACE_AT:
        x = n->p.at_x;
        y = n->p.at_y;
        break;
    case KUI_PLACE_CENTER:
        x = ((int64_t)W - w) / 2;
        y = ((int64_t)H - h) / 2;
        break;
    case KUI_PLACE_CORNER:                  /* a toast: bottom right, 16 points in */
        x = (int64_t)W - w - kui__px(ui, 16);
        y = (int64_t)H - h - kui__px(ui, 16);
        break;
    default:                                /* below; above if there is no room */
        x = a.x;
        y = (int64_t)a.y + a.h;
        if (y + h > H && (int64_t)a.y - h >= 0)
            y = (int64_t)a.y - h;
        break;
    }
    if (x + w > W)
        x = (int64_t)W - w;
    if (y + h > H)
        y = (int64_t)H - h;
    n->r.x = (int32_t)(x < 0 ? 0 : x);
    n->r.y = (int32_t)(y < 0 ? 0 : y);
    n->clip = gfx_rect_make(0, 0, W, H);
    n->vis = gfx_rect_intersect(n->r, n->clip);
    /* its contents again, from its new place (they come right after it) */
    for (uint32_t i = (uint32_t)l; i < n->subtree_end && i < ui->node_count; i++)
        if (i == (uint32_t)l || ui->nodes[i].in_layer == l)
            place_children(ui, i);
}

void kui__place(struct kui_ui *ui)
{
    ui->ink = KUI__INK_NONE;            /* the diff finds where things paint */
    struct kui_node *root = &ui->nodes[0];
    root->r.x = root->r.y = 0;
    root->clip = gfx_rect_make(0, 0, ui->width, ui->height);
    root->vis = gfx_rect_intersect(root->r, root->clip);
    for (uint32_t i = 0; i < ui->node_count; i++)
        place_children(ui, i);
    /* layers last, in order: a submenu's anchor is in the menu before it */
    for (uint32_t k = 0; k < ui->layer_count; k++)
        place_layer(ui, ui->layers[k]);
}

void kui__layout(struct kui_ui *ui)
{
    if (ui->node_count == 0)
        return;
    /* 1: widths the content asks for (the root's are the window's) */
    for (int32_t i = (int32_t)ui->node_count - 1; i > 0; i--)
        ui->nodes[i].nat_w = natural_width(ui, &ui->nodes[i]);
    ui->nodes[0].nat_w = ui->nodes[0].r.w = ui->width;
    /* 2 */
    hand_down_widths(ui);
    /* 3: now text knows its width */
    for (int32_t i = (int32_t)ui->node_count - 1; i > 0; i--)
        ui->nodes[i].nat_h = natural_height(ui, &ui->nodes[i]);
    ui->nodes[0].nat_h = ui->nodes[0].r.h = ui->height;
    /* 4, 5 */
    hand_down_heights(ui);
    /* 6 */
    kui__place(ui);
}
