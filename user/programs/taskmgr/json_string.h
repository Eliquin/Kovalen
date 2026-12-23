/*
 * json_string.h - one text as a JSON string (json_string.c), for
 * `taskmgr --json` and its host fuzzer.
 */
#ifndef TASKMGR_JSON_STRING_H
#define TASKMGR_JSON_STRING_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* `text` (up to `length` bytes or its '\0') as a JSON string with its
 * quotes, into out (`size` bytes, always '\0'-ended): quotes, backslashes
 * and control characters escaped, bytes that aren't UTF-8 as U+FFFD; cut
 * whole (never half an escape) if out is too small. Returns the length
 * written (without the '\0'); 0 if size < 3. */
size_t json_string(char *out, size_t size, const char *text, size_t length);

#endif
