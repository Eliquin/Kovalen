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

void scrollback_push(struct scrollback *sb, const struct sb_cell *line, uint32_t n,
                     struct sb_cell blank)
{
    if (sb->capacity == 0 || sb->width == 0)
        return;
    if (n > sb->width)
        n = sb->width;
    struct sb_cell *slot = sb->cells + (size_t)sb->next * sb->width;
    memcpy(slot, line, (size_t)n * sizeof *slot);
    for (uint32_t i = n; i < sb->width; i++)
        slot[i] = blank;
    sb->next = (sb->next + 1) % sb->capacity;
    if (sb->count < sb->capacity)
        sb->count++;
}

const struct sb_cell *scrollback_line(const struct scrollback *sb, uint32_t back)
{
    if (back == 0 || back > sb->count)
        return NULL;
    /* The newest line is just before `next`. */
    uint32_t index = (sb->next + sb->capacity - back) % sb->capacity;
    return sb->cells + (size_t)index * sb->width;
}
