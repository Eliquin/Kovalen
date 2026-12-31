/*
 * scrollback.c - remember the lines that scroll off the top of the text
 * console, so Shift+Page Up can show them again (drivers/screen.c).
 *
 * A RING BUFFER OF LINES
 * The memory holds `capacity` lines, each `width` cells (character +
 * colours, struct sb_cell). `next` is where the next line goes; after
 * the last slot it wraps to the first, overwriting the oldest line - so
 * the history always holds the newest `capacity` lines and never needs
 * memory after the start. Lines are text, not pixels: 8 bytes a
 * character instead of 16 x 18 pixels x 4 bytes.
 */
#include "drivers/scrollback.h"
#include "lib/string.h"

size_t scrollback_bytes(uint32_t width, uint32_t capacity)
{
    return (size_t)width * capacity * sizeof(struct sb_cell);
}

void scrollback_init(struct scrollback *sb, void *memory, uint32_t width, uint32_t capacity)
{
    sb->cells = memory;
    sb->width = width;
    sb->capacity = memory != NULL ? capacity : 0;
    sb->count = 0;
    sb->next = 0;
}

void scrollback_clear(struct scrollback *sb)
{
    sb->count = 0;
    sb->next = 0;
}

void scrollback_push_flags(struct scrollback *sb, const struct sb_cell *line, uint32_t n,
                           struct sb_cell blank, uint32_t flags)
{
    if (sb->capacity == 0 || sb->width == 0)
        return;
    if (n > sb->width)
        n = sb->width;
    struct sb_cell *slot = sb->cells + (size_t)sb->next * sb->width;
    memcpy(slot, line, (size_t)n * sizeof *slot);
    for (uint32_t i = n; i < sb->width; i++)
        slot[i] = blank;
    /* LINE FLAGS (scrollback.h): in the first cell's spare top byte; the
     * copied cells' own top bytes are cleared, so a flag never comes from
     * the line's text. */
    for (uint32_t i = 0; i < sb->width; i++)
        slot[i].bg &= 0xFFFFFF;
    slot[0].bg |= (flags & 0xFFu) << 24;
    sb->next = (sb->next + 1) % sb->capacity;
    if (sb->count < sb->capacity)
        sb->count++;
}

void scrollback_push(struct scrollback *sb, const struct sb_cell *line, uint32_t n,
                     struct sb_cell blank)
{
    scrollback_push_flags(sb, line, n, blank, 0);
}

void scrollback_keep_flagged(struct scrollback *sb, uint32_t flags)
{
    if (sb->capacity == 0 || sb->width == 0)
        return;
    /* Walk from the oldest line to the newest; a kept line moves down to
     * the next free place in that order. That place is never ahead of
     * the line read (kept <= i), so nothing is overwritten before it is
     * read, and two different slots never overlap. */
    uint32_t oldest = (sb->next + sb->capacity - sb->count) % sb->capacity;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < sb->count; i++) {
        uint32_t from = (oldest + i) % sb->capacity;
        const struct sb_cell *line = sb->cells + (size_t)from * sb->width;
        if ((sb_line_flags(line) & flags) != flags)
            continue;
        uint32_t to = (oldest + kept) % sb->capacity;
        if (to != from)
            memcpy(sb->cells + (size_t)to * sb->width, line, (size_t)sb->width * sizeof *line);
        kept++;
    }
    sb->count = kept;
    sb->next = (oldest + kept) % sb->capacity;
}

uint32_t scrollback_forget_flagged(struct scrollback *sb, uint32_t flags)
{
    if (sb->capacity == 0 || sb->width == 0 || flags == 0)
        return 0;
    /* The same in-place walk as scrollback_keep_flagged (kept <= i: a
     * line moves down only into a slot already read), keeping the lines
     * WITHOUT the flags. */
    uint32_t oldest = (sb->next + sb->capacity - sb->count) % sb->capacity;
    uint32_t kept = 0, before = sb->count;
    for (uint32_t i = 0; i < before; i++) {
        uint32_t from = (oldest + i) % sb->capacity;
        const struct sb_cell *line = sb->cells + (size_t)from * sb->width;
        if ((sb_line_flags(line) & flags) != 0)
            continue;
        uint32_t to = (oldest + kept) % sb->capacity;
        if (to != from)
            memcpy(sb->cells + (size_t)to * sb->width, line, (size_t)sb->width * sizeof *line);
        kept++;
    }
    sb->count = kept;
    sb->next = (oldest + kept) % sb->capacity;
    /* Wipe every slot not holding a kept line: the forgotten lines, the
     * copies left behind by the moves, and whatever older lines a
     * scrollback_clear or an earlier wrap left there. */
    for (uint32_t i = kept; i < sb->capacity; i++) {
        uint32_t slot = (oldest + i) % sb->capacity;
        memset(sb->cells + (size_t)slot * sb->width, 0, (size_t)sb->width * sizeof *sb->cells);
    }
    return before - kept;
}

const struct sb_cell *scrollback_line(const struct scrollback *sb, uint32_t back)
{
    if (back == 0 || back > sb->count)
        return NULL;
    /* The newest line is just before `next`. */
    uint32_t index = (sb->next + sb->capacity - back) % sb->capacity;
    return sb->cells + (size_t)index * sb->width;
}
