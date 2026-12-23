/*
 * json_text.h - text from outside as JSON string contents, one piece at a
 * time (user/lib/json_text.c). Pure: no library calls, so the host test
 * (tests/host/lib_test.c) runs exactly this code.
 *
 * command.c's JSON writer (every /bin command's --json, `files --json`)
 * passes names read from disks through it: a file name is any bytes but
 * '/' and '\0', and JSON must be valid UTF-8. So quotes, backslashes and
 * control characters are escaped, a valid UTF-8 sequence is copied as it
 * is, and anything else - a stray continuation byte, an overlong form
 * (C0 80, E0 80 80, F0 80 80 80), a surrogate (ED A0 80), past U+10FFFF
 * (F4 90 80 80), a sequence cut short - becomes \ufffd, one input byte
 * at a time.
 */
#ifndef USER_JSON_TEXT_H
#define USER_JSON_TEXT_H

#include <stddef.h>

#define JSON_TEXT_PIECE_MAX 6           /* "\u001f", "\ufffd"; UTF-8 is <= 4 */

/* The length of the valid UTF-8 sequence at s (at most `left` bytes,
 * left >= 1), or 0 if it isn't one. */
size_t json_utf8_length(const unsigned char *s, size_t left);

/* The JSON form of what starts at s (`left` >= 1 bytes) into out (not
 * '\0'-ended); returns its length (1..JSON_TEXT_PIECE_MAX) and sets
 * *used to the input bytes it stands for (>= 1). */
size_t json_text_piece(const unsigned char *s, size_t left, char out[JSON_TEXT_PIECE_MAX],
                       size_t *used);

#endif
