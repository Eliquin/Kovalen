/*
 * scrollbar.c - kui 1.4: the scroll bar a custom element that scrolls
 * itself draws and drives (kui.h "A SCROLL BAR FOR A CUSTOM ELEMENT").
 *
 * Terminal's text and Paint's canvas scroll themselves: what is in sight
 * is theirs to decide, so they are custom elements, not KUI_SCROLL
 * containers. Until 1.4 they drew look's old scroll bar by hand. This is
 * the toolkit's bar for them, in the look the owner decided
 * (DEFAULT_LOOK.md batch 2, B, "Argus"). Since 1.6 kui's own scroll
 * containers use it too (paint.c scroll_bar draws it, core.c drives it:
 * kui__container_bar), so their bars drag, page and light up the same
 * way and the two can't drift apart. At rest: a 4-point pill 2 points in from the
 * far edge, at least 24 points long, in scroll-thumb; with the pointer on
 * the bar a faint track (scroll-track) 10 points wide behind a 6-point
 * pill; on the thumb scroll-thumb-near; while dragged scroll-thumb-drag.
 *
 * The numbers are the program's, and a program can have a bug: totals
 * below zero, more in sight than there is, a position past the end, values
 * near 2^63. Each is clamped to what makes sense and the arithmetic is
 * done so it can't overflow (normalise), so nothing here draws outside
 * the bar or divides by zero, whatever it is given (the tree fuzzer feeds
 * it such numbers).
 */
#include "kui/internal.h"

/* The thumb along a track: where it starts (from the track's start) and
 * how long it is, both pixels. */
void kui__scroll_thumb(int32_t track, int32_t min_length, int64_t visible, int64_t total,
                       int64_t position, int64_t range, int32_t *at, int32_t *length)
{
    *at = 0;
    *length = 0;
    if (track <= 0 || total <= 0 || range <= 0)
        return;
    /* every product below fits in 64 bits: track < 2^21, the rest < 2^31 */
    while (total > INT32_MAX || range > INT32_MAX) {
        total >>= 1;
        range >>= 1;
        visible >>= 1;
        position >>= 1;
    }
    if (range <= 0 || total <= 0)
        return;
    if (visible < 0)
        visible = 0;
    if (position < 0)
        position = 0;
    if (position > range)
        position = range;
    int64_t th = (int64_t)track * visible / total;
    if (th < min_length)
        th = min_length;
    if (th > track)
        th = track;
    *at = (int32_t)(((int64_t)track - th) * position / range);
    *length = (int32_t)th;
}

/* The program's numbers made sane: total >= 0, visible within it, the
 * position within what can be scrolled (the range). */
static void normalise(const struct kui_scrollbar *sb, int64_t *total, int64_t *visible,
                      int64_t *position, int64_t *range)
{
    *total = sb->total > 0 ? sb->total : 0;
    *visible = sb->visible < 0 ? 0 : sb->visible > *total ? *total : sb->visible;
    *range = *total - *visible;
    *position = sb->position < 0 ? 0 : sb->position > *range ? *range : sb->position;
}

static bool usable(const struct kui_scrollbar *sb)
{
    return sb != NULL && sb->size >= sizeof(struct kui_scrollbar) && sb->rect.w > 0 &&
           sb->rect.h > 0 && sb->rect.w <= KUI_PX_LIMIT && sb->rect.h <= KUI_PX_LIMIT &&
           sb->rect.x >= -KUI_PX_LIMIT && sb->rect.x <= KUI_PX_LIMIT &&
           sb->rect.y >= -KUI_PX_LIMIT && sb->rect.y <= KUI_PX_LIMIT;
}

/* The track: its start along the bar and its length (pixels). */
static void track_of(const struct kui_scrollbar *sb, uint32_t scale, int32_t *start,
                     int32_t *length)
{
    int32_t inset = kui_scaled(2, scale);
    *start = (sb->across ? sb->rect.x : sb->rect.y) + inset;
    *length = (sb->across ? sb->rect.w : sb->rect.h) - 2 * inset;
}

struct gfx_rect kui_scrollbar_thumb(const struct kui_scrollbar *sb, uint32_t scale)
{
    struct gfx_rect none = gfx_rect_make(0, 0, 0, 0);
    if (!usable(sb))
        return none;
    int64_t total, visible, position, range;
    normalise(sb, &total, &visible, &position, &range);
    int32_t start, length, at, th;
    track_of(sb, scale, &start, &length);
    kui__scroll_thumb(length, kui_scaled(24, scale), visible, total, position, range, &at, &th);
    if (th <= 0)
        return none;                    /* everything is in sight: no thumb */
    /* the thumb's box is the bar's whole thickness (easy to hit); what is
     * drawn in it is the pill */
    return sb->across ? gfx_rect_make(start + at, sb->rect.y, th, sb->rect.h)
                      : gfx_rect_make(sb->rect.x, start + at, sb->rect.w, th);
}

enum kui_scrollbar_part kui_scrollbar_hit(const struct kui_scrollbar *sb, int32_t x, int32_t y,
                                          uint32_t scale)
{
    if (!usable(sb) || !gfx_rect_contains(sb->rect, x, y))
        return KUI_SCROLLBAR_NONE;
    struct gfx_rect thumb = kui_scrollbar_thumb(sb, scale);
    if (gfx_rect_empty(thumb))
        return KUI_SCROLLBAR_NONE;      /* nothing to scroll: the bar takes nothing */
    int32_t at = sb->across ? x : y;
    int32_t t0 = sb->across ? thumb.x : thumb.y;
    int32_t t1 = t0 + (sb->across ? thumb.w : thumb.h);
    return at < t0 ? KUI_SCROLLBAR_BACK : at >= t1 ? KUI_SCROLLBAR_FORWARD : KUI_SCROLLBAR_THUMB;
}

int64_t kui_scrollbar_position_at(const struct kui_scrollbar *sb, int32_t at, uint32_t scale)
{
    if (!usable(sb))
        return 0;
    int64_t total, visible, position, range;
    normalise(sb, &total, &visible, &position, &range);
    struct gfx_rect thumb = kui_scrollbar_thumb(sb, scale);
    int32_t start, length;
    track_of(sb, scale, &start, &length);
    int32_t free_length = length - (sb->across ? thumb.w : thumb.h);
    if (gfx_rect_empty(thumb) || range <= 0 || free_length <= 0)
        return 0;
    int64_t from = (int64_t)at - start;
    if (from <= 0)
        return 0;
    if (from >= free_length)
        return range;
    /* from < 2^21: split the range so the product stays in 64 bits */
    return range / free_length * from + range % free_length * from / free_length;
}

void kui_scrollbar_paint(struct gfx_surface *s, const struct kui_scrollbar *sb, int32_t dx,
                         int32_t dy, const struct kui_theme *theme, uint32_t scale)
{
    if (s == NULL || !usable(sb) || dx < -KUI_PX_LIMIT || dx > KUI_PX_LIMIT ||
        dy < -KUI_PX_LIMIT || dy > KUI_PX_LIMIT)
        return;
    struct gfx_rect r = gfx_rect_make(sb->rect.x + dx, sb->rect.y + dy, sb->rect.w, sb->rect.h);
    struct gfx_rect saved = s->clip;
    struct gfx_rect clip = gfx_rect_intersect(saved, r);
    if (gfx_rect_empty(clip))
        return;
    struct gfx_rect thumb = kui_scrollbar_thumb(sb, scale);
    if (gfx_rect_empty(thumb))
        return;                         /* nothing to scroll: no bar, as kui's own */
    thumb.x += dx;
    thumb.y += dy;
    gfx_set_clip(s, clip);              /* nothing outside the bar, ever */
    bool near = sb->hot != KUI_SCROLLBAR_NONE || sb->dragging;
    int32_t inset = kui_scaled(2, scale);
    int32_t thin = kui_scaled(theme != NULL ? theme->size[KUI_S_SCROLL_THIN]
                                            : kui_theme_builtin()->size[KUI_S_SCROLL_THIN], scale);
    int32_t wide = kui_scaled(theme != NULL ? theme->size[KUI_S_SCROLL_NEAR]
                                            : kui_theme_builtin()->size[KUI_S_SCROLL_NEAR], scale);
    int32_t thick = near ? wide : thin;
    if (near) {                         /* the faint track, the pill's width and its inset */
        int32_t band = wide + 2 * inset;
        struct gfx_rect t = sb->across ? gfx_rect_make(r.x, r.y + r.h - band, r.w, band)
                                       : gfx_rect_make(r.x + r.w - band, r.y, band, r.h);
        gfx_fill_round_rect(s, t, band / 2, kui_theme_color(theme, KUI_C_SCROLL_TRACK));
    }
    enum kui_color_token c = sb->dragging ? KUI_C_SCROLL_THUMB_DRAG
                           : sb->hot == KUI_SCROLLBAR_THUMB ? KUI_C_SCROLL_THUMB_NEAR
                                                            : KUI_C_SCROLL_THUMB;
    struct gfx_rect pill = sb->across
        ? gfx_rect_make(thumb.x, r.y + r.h - inset - thick, thumb.w, thick)
        : gfx_rect_make(r.x + r.w - inset - thick, thumb.y, thick, thumb.h);
    gfx_fill_round_rect(s, pill, thick / 2, kui_theme_color(theme, c));
    gfx_set_clip(s, saved);
}

/* The position set to `to`, kept in range: true if it changed. */
static bool move_to(struct kui_scrollbar *sb, int64_t to)
{
    int64_t total, visible, position, range;
    normalise(sb, &total, &visible, &position, &range);
    if (to < 0)
        to = 0;
    if (to > range)
        to = range;
    bool changed = to != sb->position;
    sb->position = to;
    return changed;
}

uint32_t kui_scrollbar_pointer(struct kui_scrollbar *sb, const struct kui_msg *m, int32_t x,
                               int32_t y, uint32_t scale)
{
    if (sb == NULL || m == NULL || sb->size < sizeof(struct kui_scrollbar))
        return 0;
    uint8_t was_hot = sb->hot;
    bool was_dragging = sb->dragging;
    uint32_t did = 0;
    switch (m->what) {
    case KUI_WHAT_HOVER:
        if (!sb->dragging)
            sb->hot = (uint8_t)kui_scrollbar_hit(sb, x, y, scale);
        break;
    case KUI_WHAT_LEAVE:
        if (!sb->dragging)
            sb->hot = KUI_SCROLLBAR_NONE;
        break;
    case KUI_WHAT_DOWN: {
        if (m->button > 1)              /* the left button only (0: before 1.3) */
            break;
        enum kui_scrollbar_part part = kui_scrollbar_hit(sb, x, y, scale);
        sb->hot = (uint8_t)part;
        if (part == KUI_SCROLLBAR_THUMB) {
            struct gfx_rect thumb = kui_scrollbar_thumb(sb, scale);
            sb->dragging = true;
            sb->grab = sb->across ? x - thumb.x : y - thumb.y;
            did |= KUI_SCROLLBAR_USED;
        } else if (part != KUI_SCROLLBAR_NONE) {
            int64_t total, visible, position, range;
            normalise(sb, &total, &visible, &position, &range);
            int64_t page = sb->page > 0 ? sb->page : visible > 0 ? visible : 1;
            if (page > range)
                page = range;
            did |= KUI_SCROLLBAR_USED;
            if (move_to(sb, part == KUI_SCROLLBAR_BACK ? position - page : position + page))
                did |= KUI_SCROLLBAR_MOVED;
        }
        break;
    }
    case KUI_WHAT_DRAG:
        if (sb->dragging) {
            did |= KUI_SCROLLBAR_USED;
            /* where the thumb's start goes: the pointer less where it was
             * taken (a drag may be far outside the element) */
            int64_t want = (int64_t)(sb->across ? x : y) - sb->grab;
            int32_t at = want > KUI_PX_LIMIT ? KUI_PX_LIMIT
                       : want < -KUI_PX_LIMIT ? -KUI_PX_LIMIT : (int32_t)want;
            if (move_to(sb, kui_scrollbar_position_at(sb, at, scale)))
                did |= KUI_SCROLLBAR_MOVED;
        }
        break;
    case KUI_WHAT_UP:
        if (sb->dragging) {
            sb->dragging = false;
            did |= KUI_SCROLLBAR_USED;
        }
        /* the window lost the keys (.value 0 away from it): nothing hot */
        sb->hot = (uint8_t)kui_scrollbar_hit(sb, x, y, scale);
        break;
    default:
        break;
    }
    if (sb->hot != was_hot || sb->dragging != was_dragging || (did & KUI_SCROLLBAR_MOVED))
        did |= KUI_SCROLLBAR_REDRAW;
    return did;
}
