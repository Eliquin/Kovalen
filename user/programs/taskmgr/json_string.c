/*
 * json_string.c - one text as a JSON string, for `taskmgr --json`
 * (json.c). No library calls at all, so the host fuzzer
 * (tools/fuzz/taskmgr) runs exactly this code.
 *
 * The texts are outside data - the kernel's program names, the accounts'
 * names, a processor's brand - so nothing about them is trusted. Each
 * piece comes from the one escaper every /bin command's --json uses too
 * (user/lib/json_text.c: quotes, backslashes and control characters
 * escaped, a byte that does not start valid UTF-8 - overlong, a
 * surrogate, past U+10FFFF, cut short - as U+FFFD; K1785 made this file
 * use it instead of a copy of its own, so the fuzzer covers both). What
 * is left here is the bound: the output never passes its buffer, a piece
 * that doesn't fit ends the string there, never half an escape, and the
 * closing quote always fits.
 */
#include "json_string.h"
#include "json_text.h"

size_t json_string(char *out, size_t size, const char *text, size_t length)
{
    if (size < 3) {
        if (size > 0)
            out[0] = '\0';
        return 0;
    }
    size_t n = 0;
    out[n++] = '"';
    const unsigned char *s = (const unsigned char *)text;
    for (size_t i = 0; i < length && s[i] != '\0';) {
        char piece[JSON_TEXT_PIECE_MAX];
        size_t used;
        /* A '\0' ends the text, so the piece never reads past it. */
        size_t left = 0;
        while (i + left < length && s[i + left] != '\0' && left < 4)
            left++;
        size_t m = json_text_piece(s + i, left, piece, &used);
        if (n + m + 2 > size)
            break;                      /* room for the quote and the '\0' */
        for (size_t k = 0; k < m; k++)
            out[n++] = piece[k];
        i += used;
    }
    out[n++] = '"';
    out[n] = '\0';
    return n;
}
