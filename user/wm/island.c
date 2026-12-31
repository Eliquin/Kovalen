/*
 * island.c - checking a live notification island as it travels
 * (protocol.h, "LIVE ISLANDS"; K1310 step 2, docs/NOTIFICATIONS.md).
 *
 * The same check runs on both sides: the window library refuses a bad
 * island before sending it (the program learns why at once), and the
 * desktop checks again on arrival, since a program can write the message
 * by hand. Everything in the message is hostile until checked here:
 * its size, the id, the kind, flags, progress and time and how they fit
 * the kind, the header's window, and every text - ended inside its field,
 * zero after the end (nothing hidden travels), well-formed UTF-8
 * (no overlong forms, no surrogates, nothing past U+10FFFF) without
 * control characters, and the icon a plain picture name.
 *
 * Pure on purpose - no system calls, no C library - so the host check
 * (tests/host/islands_test.c, `make islands-host-test`) runs it with the
 * sanitizers, over made-up and random messages.
 */
#include <stdbool.h>
#include "wm/protocol.h"

/* Is `text` (the field of `size` bytes) a clean UTF-8 string: ended
 * inside the field, zero after its end, no control characters, every
 * sequence well-formed? `may_be_empty` is false for a title. */
static bool clean_text(const char *field, size_t size, bool may_be_empty)
{
    const unsigned char *p = (const unsigned char *)field;
    size_t len = 0;
    while (len < size && p[len] != 0)
        len++;
    if (len == size || (len == 0 && !may_be_empty))
        return false;                   /* not ended inside its field, or empty */
    for (size_t i = len; i < size; i++)
        if (p[i] != 0)
            return false;               /* bytes after the end: nothing hides */
    for (size_t i = 0; i < len;) {
        unsigned char c = p[i];
        if (c < 0x20 || c == 0x7F)
            return false;               /* control: no newlines, no escapes */
        if (c < 0x80) {
            i++;
            continue;
        }
        uint32_t code;
        size_t n;
        if (c >= 0xC2 && c <= 0xDF) {
            code = c & 0x1F;
            n = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            code = c & 0x0F;
            n = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            code = c & 0x07;
            n = 4;
        } else {
            return false;               /* a continuation byte, C0/C1, F5+ */
        }
        if (i + n > len)
            return false;               /* cut short */
        for (size_t k = 1; k < n; k++) {
            if ((p[i + k] & 0xC0) != 0x80)
                return false;
            code = code << 6 | (p[i + k] & 0x3F);
        }
        if ((n == 3 && code < 0x800) || (n == 4 && code < 0x10000) || code > 0x10FFFF ||
            (code >= 0xD800 && code <= 0xDFFF))
            return false;               /* overlong, past Unicode, a surrogate */
        if (code >= 0x80 && code <= 0x9F)
            return false;               /* C1 controls */
        i += n;
    }
    return true;
}

/* A picture's name: "" or a-z, 0-9, '-' and '_' (icon_get's /res names). */
static bool clean_icon(const char *field, size_t size)
{
    if (!clean_text(field, size, true))
        return false;
    for (size_t i = 0; i < size && field[i] != '\0'; i++) {
        char c = field[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
    }
    return true;
}

uint32_t wm_island_check(const struct wm_island_set *m, size_t size)
{
    if (m == NULL || size != sizeof *m)
        return WM_ISLAND_RULE_SIZE;
    if (m->id >= WM_ISLANDS_PER_PROGRAM)
        return WM_ISLAND_RULE_ID;
    if (m->kind != WM_ISLAND_MESSAGE && m->kind != WM_ISLAND_PROGRESS &&
        m->kind != WM_ISLAND_REMINDER)
        return WM_ISLAND_RULE_KIND;
    if ((m->flags & ~WM_ISLAND_FLAGS_KNOWN) != 0)
        return WM_ISLAND_RULE_FLAGS;
    if (m->kind == WM_ISLAND_PROGRESS) {
        if (m->progress > WM_ISLAND_PER_MILLE && m->progress != WM_ISLAND_BUSY)
            return WM_ISLAND_RULE_PROGRESS;
        if (m->seconds_left > WM_ISLAND_SECONDS_MAX && m->seconds_left != WM_ISLAND_NO_TIME)
            return WM_ISLAND_RULE_TIME;
    } else {
        if (m->progress != WM_ISLAND_NO_PROGRESS)
            return WM_ISLAND_RULE_PROGRESS;
        if (m->seconds_left != WM_ISLAND_NO_TIME)
            return WM_ISLAND_RULE_TIME;
    }
    if (m->header.window != 0)
        return WM_ISLAND_RULE_RESERVED;
    if (!clean_text(m->title, sizeof m->title, false))
        return WM_ISLAND_RULE_TITLE;
    if (!clean_text(m->body, sizeof m->body, true))
        return WM_ISLAND_RULE_BODY;
    if (!clean_icon(m->icon, sizeof m->icon))
        return WM_ISLAND_RULE_ICON;
    for (int b = 0; b < WM_ISLAND_BUTTONS; b++)
        if (!clean_text(m->buttons[b], sizeof m->buttons[b], true))
            return WM_ISLAND_RULE_BUTTONS;
    if (m->buttons[0][0] == '\0' && m->buttons[1][0] != '\0')
        return WM_ISLAND_RULE_BUTTONS;  /* the first before the second */
    return WM_ISLAND_RULE_NONE;
}

const char *wm_island_rule_text(uint32_t rule)
{
    static const char *const words[] = {
        [WM_ISLAND_RULE_NONE]         = "Fine.",
        [WM_ISLAND_RULE_SIZE]         = "The message is not an island's size.",
        [WM_ISLAND_RULE_ID]           = "The id is past the islands a program may keep.",
        [WM_ISLAND_RULE_KIND]         = "The kind is not message, progress or reminder.",
        [WM_ISLAND_RULE_FLAGS]        = "A flag is not ongoing or urgent.",
        [WM_ISLAND_RULE_PROGRESS]     = "The progress is out of range, or the kind has none.",
        [WM_ISLAND_RULE_TIME]         = "The time left is out of range, or the kind has none.",
        [WM_ISLAND_RULE_TITLE]        = "The title is empty or not clean text.",
        [WM_ISLAND_RULE_BODY]         = "The text is not clean text.",
        [WM_ISLAND_RULE_ICON]         = "The icon is not a picture's name.",
        [WM_ISLAND_RULE_BUTTONS]      = "A button's label is not clean text, or a second "
                                        "button came without a first.",
        [WM_ISLAND_RULE_RESERVED]     = "A reserved field is not 0.",
        [WM_ISLAND_RULE_LIMIT]        = "The desktop holds as many live islands as it keeps.",
        [WM_ISLAND_RULE_SWITCHED_OFF] = "The person switched this app's notifications off.",
        [WM_ISLAND_RULE_UNNAMED]      = "The sender could not be named.",
        [WM_ISLAND_RULE_RATE]         = "Too many new islands: at most 4 in 10 seconds.",
    };
    return rule <= WM_ISLAND_RULE_LAST ? words[rule] : "An unknown rule.";
}
