/*
 * paste.c - pasted text made safe before it reaches a shell (audit 17 F3).
 *
 * Text on the clipboard comes from anywhere - a web page, a document, a
 * program - and a shell runs what it is given with the person's rights.
 * So a paste is hostile input, as Windows Terminal treats it:
 *
 *   - Control characters are taken out, but tabs and new lines: ESC, ^C,
 *     ^D, ^U, ^Z and the rest would drive the shell or a raw-mode program
 *     as if typed. C1 controls (U+0080-U+009F) go too, and the bidi
 *     marks, overrides and isolates (U+061C, U+200E, U+200F,
 *     U+202A-U+202E, U+2066-U+2069), which make a command read
 *     differently from what runs.
 *   - Windows line ends ("\r\n") and lone "\r" become "\n".
 *   - Bytes that are not UTF-8 by RFC 3629 (overlong forms, surrogates,
 *     past U+10FFFF, cut short) are dropped, never passed on.
 *   - A single line loses the new line at its end (Windows Terminal's
 *     "trimPaste"): the person presses Enter, it doesn't run on its own.
 *
 * Whether to ask first (paste_should_ask): text with a new line left in
 * it (each line runs as a command when it arrives - the copy-paste trick
 * hides a second command in a "one-liner") or more than PASTE_LARGE bytes.
 * main.c shows the question and feeds the paste to the shell as the
 * kernel's input ring has room (it holds 1 KB; nothing is dropped).
 *
 * No window here: selftest.c checks every rule.
 */
#include "kovalen.h"
#include "terminal.h"

/* A code point a paste never carries: C1 controls and the bidi controls
 * that reorder what is shown (Trojan Source, CVE-2021-42574). */
static bool unsafe_code_point(uint32_t c)
{
    return (c >= 0x80 && c <= 0x9F) || c == 0x061C || c == 0x200E || c == 0x200F ||
           (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
}

size_t paste_clean(char *text, size_t length)
{
    size_t out = 0, i = 0;
    while (i < length) {
        uint8_t b = (uint8_t)text[i];
        if (b == '\r') {
            text[out++] = '\n';
            i++;
            if (i < length && text[i] == '\n')
                i++;
            continue;
        }
        if (b < 0x80) {
            if (b == '\n' || b == '\t' || (b >= 0x20 && b != 0x7F))
                text[out++] = (char)b;
            i++;
            continue;
        }
        size_t n;
        uint32_t c, min;
        if (b >= 0xC2 && b <= 0xDF) {
            n = 2;
            c = b & 0x1Fu;
            min = 0x80;
        } else if (b >= 0xE0 && b <= 0xEF) {
            n = 3;
            c = b & 0x0Fu;
            min = 0x800;
        } else if (b >= 0xF0 && b <= 0xF4) {
            n = 4;
            c = b & 0x07u;
            min = 0x10000;
        } else {
            i++;                        /* not a lead byte: dropped */
            continue;
        }
        if (n > length - i) {
            i++;                        /* cut short at the end */
            continue;
        }
        size_t k = 1;
        for (; k < n && ((uint8_t)text[i + k] & 0xC0) == 0x80; k++)
            c = (c << 6) | ((uint8_t)text[i + k] & 0x3Fu);
        if (k < n) {
            i++;                        /* cut short: the lead goes, the
                                           next byte is looked at afresh */
            continue;
        }
        if (c < min || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF || unsafe_code_point(c)) {
            i += n;
            continue;
        }
        memmove(text + out, text + i, n);
        out += n;
        i += n;
    }
    /* One line: no Enter at its end. */
    size_t end = out;
    while (end > 0 && text[end - 1] == '\n')
        end--;
    if (memchr(text, '\n', end) == NULL)
        out = end;
    return out;
}

uint32_t paste_lines(const char *text, size_t length)
{
    uint32_t lines = 0;
    for (size_t i = 0; i < length; i++)
        if (text[i] == '\n' && lines < UINT32_MAX)
            lines++;
    if (length > 0 && text[length - 1] != '\n' && lines < UINT32_MAX)
        lines++;
    return lines;
}

bool paste_should_ask(const char *text, size_t length)
{
    return length > PASTE_LARGE || memchr(text, '\n', length) != NULL;
}

size_t paste_preview(const char *text, size_t length, char *out, size_t size)
{
    if (size == 0)
        return 0;
    size_t n = 0, i = 0;
    uint32_t lines = 0;
    while (i < length && lines < PASTE_PREVIEW_LINES) {
        const char *nl = memchr(text + i, '\n', length - i);
        size_t line = nl != NULL ? (size_t)(nl - (text + i)) : length - i;
        size_t take = line;
        bool cut = false;
        if (take > PASTE_PREVIEW_COLUMNS) {
            take = PASTE_PREVIEW_COLUMNS;
            while (take > 0 && ((uint8_t)text[i + take] & 0xC0) == 0x80)
                take--;                 /* on a character's boundary */
            cut = true;
        }
        /* the line, "..." if cut, '\n' between lines; what doesn't fit in
         * `out` is left out whole (it stays valid UTF-8) */
        size_t need = take + (cut ? 3 : 0) + (lines > 0 ? 1 : 0);
        if (n + need + 1 > size)
            break;
        if (lines > 0)
            out[n++] = '\n';
        memcpy(out + n, text + i, take);
        n += take;
        if (cut) {
            memcpy(out + n, "...", 3);
            n += 3;
        }
        lines++;
        i += line + (nl != NULL ? 1 : 0);
    }
    out[n] = '\0';
    return n;
}

size_t paste_char_tail(const char *text, size_t length, size_t at)
{
    size_t tail = 0;
    /* Continuation bytes (10xxxxxx) at `at` belong to the character begun
     * before it; a clean text has at most three. */
    while (at > 0 && at + tail < length && tail < 3 &&
           ((unsigned char)text[at + tail] & 0xC0) == 0x80)
        tail++;
    return tail;
}
