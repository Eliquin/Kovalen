/*
 * islands.c - the notification islands' places and moves (islands.h has
 * the rules and the picture). Pure: the host test checks it with
 * -Wall -Wextra -Werror and ASan/UBSan (make islands-host-test).
 */
#include "islands.h"

struct island_spot island_spot_for(enum prefs_popup_position position, enum island_edge follow)
{
    switch (position) {
    case PREFS_POPUP_TOP_CENTER:    return (struct island_spot){ ISLAND_EDGE_TOP, ISLAND_ALIGN_CENTER };
    case PREFS_POPUP_TOP_LEFT:      return (struct island_spot){ ISLAND_EDGE_TOP, ISLAND_ALIGN_START };
    case PREFS_POPUP_TOP_RIGHT:     return (struct island_spot){ ISLAND_EDGE_TOP, ISLAND_ALIGN_END };
    case PREFS_POPUP_BOTTOM_CENTER: return (struct island_spot){ ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_CENTER };
    case PREFS_POPUP_BOTTOM_LEFT:   return (struct island_spot){ ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_START };
    case PREFS_POPUP_BOTTOM_RIGHT:  return (struct island_spot){ ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_END };
    case PREFS_POPUP_FOLLOW:
    case PREFS_POPUP_POSITIONS:
        break;
    }
    switch (follow) {
    case ISLAND_EDGE_BOTTOM: return (struct island_spot){ ISLAND_EDGE_BOTTOM, ISLAND_ALIGN_CENTER };
    case ISLAND_EDGE_LEFT:   return (struct island_spot){ ISLAND_EDGE_LEFT, ISLAND_ALIGN_START };
    case ISLAND_EDGE_RIGHT:  return (struct island_spot){ ISLAND_EDGE_RIGHT, ISLAND_ALIGN_START };
    case ISLAND_EDGE_TOP:    break;
    }
    return (struct island_spot){ ISLAND_EDGE_TOP, ISLAND_ALIGN_CENTER };
}

/* Where something `size` long goes along a stretch [start, start+room)
 * for `align`, ISLAND_MARGIN from the ends it is pushed against. */
static int32_t along(int32_t start, int32_t room, int32_t size, enum island_align align)
{
    switch (align) {
    case ISLAND_ALIGN_START: return start + ISLAND_MARGIN;
    case ISLAND_ALIGN_END:   return start + room - ISLAND_MARGIN - size;
    case ISLAND_ALIGN_CENTER: break;
    }
    return start + (room - size) / 2;
}

int island_layout(struct island_box work, struct island_spot spot, int32_t distance,
                  const int32_t *w, const int32_t *h, int n, struct island_box *out)
{
    if (n <= 0 || n > ISLANDS_SHOWN || work.w <= 0 || work.h <= 0)
        return 0;
    if (distance < 0)
        distance = 0;
    if (distance > (int32_t)PREFS_POPUP_DISTANCE_MAX)
        distance = (int32_t)PREFS_POPUP_DISTANCE_MAX;
    int32_t widest = work.w - 2 * ISLAND_MARGIN;
    if (widest < 1)
        widest = 1;
    /* a side stack as a whole: its height, for CENTER and END */
    int32_t total = 0;
    for (int i = 0; i < n; i++)
        total += (h[i] > 0 ? h[i] : 0) + (i > 0 ? ISLAND_GAP : 0);
    int32_t run = 0;                    /* how far from the first's place */
    for (int i = 0; i < n; i++) {
        int32_t bw = w[i] < 1 ? 1 : w[i] > widest ? widest : w[i];
        int32_t bh = h[i] < 0 ? 0 : h[i];
        struct island_box b = { 0, 0, bw, bh };
        switch (spot.edge) {
        case ISLAND_EDGE_TOP:
            b.x = along(work.x, work.w, bw, spot.align);
            b.y = work.y + distance + run;
            break;
        case ISLAND_EDGE_BOTTOM:
            b.x = along(work.x, work.w, bw, spot.align);
            b.y = work.y + work.h - distance - run - bh;
            break;
        case ISLAND_EDGE_LEFT:
        case ISLAND_EDGE_RIGHT:
            b.x = spot.edge == ISLAND_EDGE_LEFT ? work.x + distance
                                                : work.x + work.w - distance - bw;
            b.y = along(work.y, work.h, total, spot.align) + run;
            break;
        }
        run += bh + ISLAND_GAP;
        out[i] = b;
    }
    return n;
}

struct island_box island_entry(struct island_box to, enum island_edge edge, int32_t distance)
{
    if (distance < 0)
        distance = 0;
    switch (edge) {
    case ISLAND_EDGE_TOP:    to.y -= to.h + distance; break;
    case ISLAND_EDGE_BOTTOM: to.y += to.h + distance; break;
    case ISLAND_EDGE_LEFT:   to.x -= to.w + distance; break;
    case ISLAND_EDGE_RIGHT:  to.x += to.w + distance; break;
    }
    return to;
}

/* a + (b - a) * f / 1024, rounded towards b's side evenly */
static int32_t step(int32_t a, int32_t b, int64_t f)
{
    int64_t d = (int64_t)b - a;
    return (int32_t)(a + (d * f + (d >= 0 ? 512 : -512)) / 1024);
}

struct island_box island_moving(struct island_box from, struct island_box to, uint64_t elapsed,
                                uint32_t motion)
{
    if (motion == 0 || elapsed >= motion)
        return to;
    /* ease-out cubic: 1 - (1 - t)^3, in 1/1024ths (integers: no float in
     * the desktop's hot path, and the same answer on the host) */
    int64_t t = (int64_t)(elapsed * 1024u / motion);
    int64_t u = 1024 - t;
    int64_t f = 1024 - u * u / 1024 * u / 1024;
    struct island_box b = {
        step(from.x, to.x, f), step(from.y, to.y, f), step(from.w, to.w, f), step(from.h, to.h, f),
    };
    return b;
}

/* ------------------------------------------------- the progress line -- */

/* Append `text` at *at, never past size - 1, never half a letter. */
static void add(char *out, size_t size, size_t *at, const char *text)
{
    const char *p = text;
    while (*p != '\0' && *at + 1 < size)
        out[(*at)++] = *p++;
    /* Cut short in the middle of a letter (the next byte continues it):
     * back off to that letter's first byte, so no half letter is left. */
    if (*p != '\0' && ((unsigned char)*p & 0xC0) == 0x80) {
        while (*at > 0 && ((unsigned char)out[*at - 1] & 0xC0) == 0x80)
            (*at)--;
        if (*at > 0)
            (*at)--;                    /* the cut letter's lead byte */
    }
    out[*at] = '\0';
}

static void add_number(char *out, size_t size, size_t *at, uint32_t n)
{
    char digits[11];
    int k = 0;
    do {
        digits[k++] = (char)('0' + n % 10);
        n /= 10;
    } while (n > 0);
    char text[12];
    int t = 0;
    while (k > 0)
        text[t++] = digits[--k];
    text[t] = '\0';
    add(out, size, at, text);
}

#define DOT " \xC2\xB7 "                /* " · " */

void island_progress_line(uint16_t progress, uint32_t seconds_left, const char *body, char *out,
                          size_t size)
{
    if (size == 0)
        return;
    size_t at = 0;
    out[0] = '\0';
    if (progress <= 1000) {
        add_number(out, size, &at, progress / 10u);     /* 999 is 99%: not done yet */
        add(out, size, &at, "%");
    } else {
        add(out, size, &at, "Working\xE2\x80\xA6");    /* "Working…" */
    }
    if (seconds_left != 0xFFFFFFFFu) {
        add(out, size, &at, DOT);
        if (seconds_left < 60) {
            add_number(out, size, &at, seconds_left);
            add(out, size, &at, " s left");
        } else if (seconds_left < 3600) {
            add_number(out, size, &at, (seconds_left + 59) / 60);
            add(out, size, &at, " min left");
        } else {
            uint32_t minutes = (seconds_left + 59) / 60;
            add_number(out, size, &at, minutes / 60);
            add(out, size, &at, " h");
            if (minutes % 60 != 0) {
                add(out, size, &at, " ");
                add_number(out, size, &at, minutes % 60);
                add(out, size, &at, " min");
            }
            add(out, size, &at, " left");
        }
    }
    if (body != NULL && body[0] != '\0') {
        add(out, size, &at, DOT);
        add(out, size, &at, body);
    }
}

/* ---------------------------------------- the media island (step 3) -- */

uint32_t island_media_position(uint32_t position, uint32_t length, bool playing, uint64_t since)
{
    const uint64_t cap = 7ull * 24 * 3600 * 1000;      /* WM_MEDIA_TIME_MAX */
    uint64_t at = position;
    if (playing)
        at += since > cap ? cap : since;
    if (length != 0 && at > length)
        at = length;
    if (at > cap)
        at = cap;
    return (uint32_t)at;
}

void island_media_time(uint32_t ms, char *out, size_t size)
{
    size_t at = 0;
    out[0] = '\0';
    uint32_t s = ms / 1000;
    uint32_t h = s / 3600, m = (s / 60) % 60, sec = s % 60;
    if (h > 0) {
        add_number(out, size, &at, h);
        add(out, size, &at, ":");
        if (m < 10)
            add(out, size, &at, "0");
    }
    add_number(out, size, &at, h > 0 ? m : s / 60);
    add(out, size, &at, sec < 10 ? ":0" : ":");
    add_number(out, size, &at, sec);
}

bool island_media_wanted(uint8_t state, uint64_t paused_for, uint64_t keep)
{
    if (state == 1)
        return true;
    if (state == 2)
        return paused_for < keep;
    return false;
}

uint32_t island_media_seek_at(int32_t x, int32_t x0, int32_t w, uint32_t length)
{
    if (length == 0 || w <= 0)
        return 0;
    int64_t d = (int64_t)x - x0;
    if (d < 0)
        d = 0;
    if (d > w)
        d = w;
    return (uint32_t)((uint64_t)length * (uint64_t)d / (uint64_t)w);
}
