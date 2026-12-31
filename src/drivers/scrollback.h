/*
 * scrollback.h - the text console's memory of lines that scrolled off
 * the top of the screen (see scrollback.c), and the "cell": one
 * character of text with its colours.
 *
 * Pure bookkeeping: no drawing, no locking, no allocation. screen.c
 * gives it memory once and calls it with the console lock held.
 */
#ifndef DRIVERS_SCROLLBACK_H
#define DRIVERS_SCROLLBACK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
 * One text cell: what the screen shows in one character box. The font
 * draws U+0000-U+00FF (anything else as '?'), so the character fits in
 * the top byte next to the 24-bit foreground colour; 8 bytes a cell.
 */
struct sb_cell {
    uint32_t char_fg;       /* character << 24 | foreground 0xRRGGBB */
    uint32_t bg;            /* background 0xRRGGBB                   */
};

static inline struct sb_cell sb_cell_make(uint32_t codepoint, uint32_t fg, uint32_t bg)
{
    uint32_t c = codepoint <= 0xFF ? codepoint : '?';
    return (struct sb_cell){ (c << 24) | (fg & 0xFFFFFF), bg & 0xFFFFFF };
}
static inline uint32_t sb_cell_char(struct sb_cell cell) { return cell.char_fg >> 24; }
static inline uint32_t sb_cell_fg(struct sb_cell cell)   { return cell.char_fg & 0xFFFFFF; }
static inline uint32_t sb_cell_bg(struct sb_cell cell)   { return cell.bg & 0xFFFFFF; }

/*
 * LINE FLAGS. A kept line's first cell carries the line's flags in the
 * top byte of its `bg` (free: colours are 24 bits; sb_cell_bg masks it
 * off). SB_LINE_KERNEL: a kernel message (screen.c, KERNEL MESSAGES
 * SURVIVE), which a program's ESC [ 3 J does not forget. SB_LINE_SECRET:
 * the line showed text written for the screen only (the encrypted homes'
 * recovery key, K1220), which screen_forget_secrets removes and wipes.
 */
#define SB_LINE_KERNEL  0x01u
#define SB_LINE_SECRET  0x02u
static inline uint32_t sb_line_flags(const struct sb_cell *line) { return line[0].bg >> 24; }

/* A ring of `capacity` lines of `width` cells each. */
struct scrollback {
    struct sb_cell *cells;  /* capacity * width                         */
    uint32_t width;         /* cells in one line                        */
    uint32_t capacity;      /* lines it can hold                        */
    uint32_t count;         /* lines it holds now (<= capacity)         */
    uint32_t next;          /* the line the next push overwrites        */
};

/* Bytes needed for `capacity` lines of `width` cells. */
size_t scrollback_bytes(uint32_t width, uint32_t capacity);
/* Use `memory` (scrollback_bytes(width, capacity) of it); starts empty. */
void scrollback_init(struct scrollback *sb, void *memory, uint32_t width, uint32_t capacity);
/* Forget every line. */
void scrollback_clear(struct scrollback *sb);
/* Keep a line: `n` cells (at most `width`; the rest is filled with
 * `blank`). When full, the oldest line is overwritten. */
void scrollback_push(struct scrollback *sb, const struct sb_cell *line, uint32_t n,
                     struct sb_cell blank);
/* The same, with LINE FLAGS (SB_LINE_*) for the kept line. */
void scrollback_push_flags(struct scrollback *sb, const struct sb_cell *line, uint32_t n,
                           struct sb_cell blank, uint32_t flags);
/* Forget every line without all of `flags` (SB_LINE_*); the others stay,
 * in their order, the newest still newest. In place, no memory. */
void scrollback_keep_flagged(struct scrollback *sb, uint32_t flags);
/* Forget every line with any of `flags` (SB_LINE_*) and ZERO the memory
 * they held (and every slot no line uses now), so nothing of them stays
 * in RAM; the others stay, in their order. Returns the lines forgotten. */
uint32_t scrollback_forget_flagged(struct scrollback *sb, uint32_t flags);
/* Line `back` lines up from the bottom: 1 = the newest, count = the
 * oldest. NULL if there is no such line. `width` cells long. */
const struct sb_cell *scrollback_line(const struct scrollback *sb, uint32_t back);

#endif
