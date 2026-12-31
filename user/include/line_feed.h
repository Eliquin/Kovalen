/*
 * line_feed.h - whole lines out of a stream read in pieces (`notify
 * --live` reads its changes this way, K1310). Pure and header-only, so
 * the host test (tests/host/islands_test.c) checks it byte by byte.
 *
 * Lines end at '\n' or '\r' (empty lines are skipped). A line longer
 * than the buffer holds is never cut and used in part: it is reported
 * once as too long (LINE_FEED_TOO_LONG) and skipped to its end. At the
 * end of the stream, line_feed_end gives the last line even without a
 * newline - a here-document's or a file's last line counts too.
 */
#ifndef KOVALEN_LINE_FEED_H
#define KOVALEN_LINE_FEED_H

#include <stdbool.h>
#include <stddef.h>

enum line_feed_what { LINE_FEED_LINE, LINE_FEED_TOO_LONG };

struct line_feed {
    char  *buf;                         /* the caller's, `size` bytes       */
    size_t size;
    size_t used;
    bool   too_long;                    /* in a line already reported       */
};

/* For each line (or too-long line) in data: fn(ctx, what, line) - the
 * line '\0'-ended in the buffer, "" for TOO_LONG. */
typedef void (*line_feed_fn)(void *ctx, enum line_feed_what what, const char *line);

static inline void line_feed_init(struct line_feed *f, char *buf, size_t size)
{
    f->buf = buf;
    f->size = size;
    f->used = 0;
    f->too_long = false;
}

static inline void line_feed_put(struct line_feed *f, const char *data, size_t n,
                                 line_feed_fn fn, void *ctx)
{
    for (size_t k = 0; k < n; k++) {
        char c = data[k];
        if (c == '\n' || c == '\r') {
            f->buf[f->used] = '\0';
            if (!f->too_long && f->used > 0)
                fn(ctx, LINE_FEED_LINE, f->buf);
            f->used = 0;
            f->too_long = false;
        } else if (f->too_long) {
            continue;
        } else if (f->used + 1 < f->size) {
            f->buf[f->used++] = c;
        } else {
            f->used = 0;
            f->too_long = true;
            fn(ctx, LINE_FEED_TOO_LONG, "");
        }
    }
}

/* The stream ended: its last line, if it had no newline. */
static inline void line_feed_end(struct line_feed *f, line_feed_fn fn, void *ctx)
{
    if (!f->too_long && f->used > 0) {
        f->buf[f->used] = '\0';
        fn(ctx, LINE_FEED_LINE, f->buf);
    }
    f->used = 0;
    f->too_long = false;
}

#endif
