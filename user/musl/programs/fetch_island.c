/*
 * fetch_island.c - `fetch`'s download island, its decisions and words
 * (K1322; fetch_island.h says what and why). Pure: no system call, so the
 * host check runs it with the sanitizers.
 */
#include "fetch_island.h"

#include <stdio.h>
#include <string.h>

bool fetch_island_allowed(bool quiet, bool agent)
{
    return !quiet && !agent;
}

bool fetch_island_due(uint64_t started_ms, uint64_t sent_ms, uint64_t now_ms)
{
    if (now_ms < started_ms || now_ms - started_ms < FETCH_ISLAND_AFTER_MS)
        return false;
    return sent_ms == 0 || now_ms < sent_ms || now_ms - sent_ms >= FETCH_ISLAND_EVERY_MS;
}

void fetch_island_size(char *out, size_t size, uint64_t bytes)
{
    if (bytes < (1ull << 20)) {
        snprintf(out, size, "%llu KB", (unsigned long long)(bytes / 1024));
        return;
    }
    bool giga = bytes >= (1ull << 30);
    uint64_t unit = giga ? 1ull << 30 : 1ull << 20;
    uint64_t whole = bytes / unit, tenth = (bytes % unit) * 10 / unit;
    snprintf(out, size, "%llu.%llu %s", (unsigned long long)whole, (unsigned long long)tenth,
             giga ? "GB" : "MB");
}

/* The length of the well-formed UTF-8 sequence at `s` (no overlong form,
 * no surrogate, nothing past U+10FFFF), or 0. */
static size_t utf8_length(const unsigned char *s)
{
    if (s[0] < 0x80)
        return 1;
    size_t n = s[0] >= 0xC2 && s[0] <= 0xDF ? 2 : s[0] >= 0xE0 && s[0] <= 0xEF ? 3
             : s[0] >= 0xF0 && s[0] <= 0xF4 ? 4 : 0;
    if (n == 0)
        return 0;
    for (size_t i = 1; i < n; i++)
        if ((s[i] & 0xC0) != 0x80)
            return 0;
    if (n == 3 && ((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] >= 0xA0)))
        return 0;
    if (n == 4 && ((s[0] == 0xF0 && s[1] < 0x90) || (s[0] == 0xF4 && s[1] >= 0x90)))
        return 0;
    return n;
}

/* `name`'s last part, cleaned (controls and broken bytes '?'), into `out`
 * of `room` bytes (room > 3); cut at a letter's start with "..." if it is
 * longer. Cleaning keeps the length (one '?' for each bad byte), so
 * whether it fits is known at the start. */
static void clean_name(char *out, size_t room, const char *name)
{
    const char *slash = strrchr(name, '/');
    if (slash != NULL && slash[1] != '\0')
        name = slash + 1;
    bool cut = strlen(name) >= room;
    size_t limit = cut ? room - 4 : room - 1;   /* the letters' bytes */
    size_t used = 0;
    const unsigned char *p = (const unsigned char *)name;
    while (*p != '\0') {
        size_t n = utf8_length(p);
        /* C0 controls, DEL, and the C1 controls U+0080..U+009F */
        bool bad = n == 0 || (n == 1 && (*p < 0x20 || *p == 0x7F)) ||
                   (n == 2 && p[0] == 0xC2 && p[1] < 0xA0);
        size_t take = bad ? 1 : n;
        if (used + take > limit)
            break;
        if (bad)
            out[used] = '?';
        else
            memcpy(out + used, p, n);
        used += take;
        p += take;
    }
    if (cut) {
        memcpy(out + used, "...", 3);
        used += 3;
    }
    out[used] = '\0';
}

void fetch_island_make(struct fetch_island *out, const char *name, uint64_t bytes,
                       uint64_t expected, uint64_t elapsed_ms)
{
    memset(out, 0, sizeof *out);
    static const char lead[] = "Downloading ";
    memcpy(out->title, lead, sizeof lead - 1);
    clean_name(out->title + sizeof lead - 1, sizeof out->title - (sizeof lead - 1),
               name != NULL && name[0] != '\0' ? name : "a file");

    /* The rate over the whole download, as the terminal's line says it. */
    uint64_t rate = elapsed_ms > 0 ? bytes / elapsed_ms * 1000 + bytes % elapsed_ms * 1000 /
                                                                  elapsed_ms : 0;
    char done[24], total[24], speed[24];
    fetch_island_size(done, sizeof done, bytes);
    fetch_island_size(speed, sizeof speed, rate);
    if (expected > 0) {
        fetch_island_size(total, sizeof total, expected);
        snprintf(out->body, sizeof out->body, "%s of %s \xc2\xb7 %s/s", done, total, speed);
    } else {
        snprintf(out->body, sizeof out->body, "%s \xc2\xb7 %s/s", done, speed);
    }

    uint16_t progress = WM_ISLAND_BUSY;
    uint32_t seconds = 0;               /* the library's "unknown" */
    if (expected > 0) {
        if (bytes >= expected)
            progress = WM_ISLAND_PER_MILLE;
        else
            progress = (uint16_t)(expected > UINT64_MAX / WM_ISLAND_PER_MILLE
                                      ? bytes / (expected / WM_ISLAND_PER_MILLE)
                                      : bytes * WM_ISLAND_PER_MILLE / expected);
        if (rate > 0 && expected > bytes) {
            uint64_t rest = expected - bytes;
            uint64_t left = rest / rate + (rest % rate != 0);
            seconds = left > WM_ISLAND_SECONDS_MAX ? WM_ISLAND_SECONDS_MAX : (uint32_t)left;
        }
    }
    out->island.kind = WM_ISLAND_PROGRESS;
    out->island.flags = WM_ISLAND_ONGOING;
    out->island.progress = progress;
    out->island.seconds_left = seconds;
    out->island.title = out->title;
    out->island.body = out->body;
    out->island.icon = "transfers";
    out->island.buttons[FETCH_ISLAND_STOP] = "Stop";
}

bool fetch_island_stop_pressed(const struct wm_island_event *e)
{
    return e->id == FETCH_ISLAND_ID && e->what == WM_ISLAND_EV_BUTTON &&
           e->button == FETCH_ISLAND_STOP;
}
