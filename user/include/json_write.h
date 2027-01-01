/*
 * json_write.h - the one JSON writer of the /bin commands' --json
 * (user/lib/json_write.c; K1790, docs/JSON_OUTPUT.md).
 *
 * Pure: no system calls and no C library, so the host test
 * (tests/host/json_write_test.c, with the sanitizers) runs exactly this
 * code. command.c puts it behind its json_* calls with the command's
 * buffered standard output as the sink; any other program can use it
 * with a sink of its own.
 *
 * What it guarantees: every string goes through json_text.c (escaped,
 * valid UTF-8, a bad byte as \ufffd); commas and colons are placed by
 * the writer, never by the caller; numbers are written as JSON numbers
 * (decimal integers, no floats: fixed-point values name their unit, as
 * "celsius_tenths"); nesting is bounded (JSON_WRITE_DEPTH), and a call
 * that breaks the shape - a key inside an array, no key inside an object,
 * a close with nothing open, too deep - writes nothing and sets
 * `misused`: a bug in the caller, which command.c turns into a loud
 * assertion.
 *
 * json_whole is the strict reader the self-tests and the host test use
 * to say that an output is one whole JSON value (RFC 8259's grammar).
 */
#ifndef USER_JSON_WRITE_H
#define USER_JSON_WRITE_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define JSON_WRITE_DEPTH 8

typedef void (*json_sink)(void *context, const char *data, size_t size);

struct json_writer {
    json_sink sink;
    void     *context;
    unsigned  depth;                    /* objects and arrays open now      */
    bool      comma[JSON_WRITE_DEPTH];  /* a value already in this one      */
    char      closer[JSON_WRITE_DEPTH]; /* '}' or ']'                       */
    bool      misused;                  /* a call broke the shape (a bug)   */
};

void json_write_start(struct json_writer *w, json_sink sink, void *context);

/* Within the object or array open now: `key` for an object, NULL inside
 * an array (and for the outermost value, at depth 0). */
void json_write_string(struct json_writer *w, const char *key, const char *value,
                       size_t length);
void json_write_int(struct json_writer *w, const char *key, int64_t value);
void json_write_uint(struct json_writer *w, const char *key, uint64_t value);
void json_write_bool(struct json_writer *w, const char *key, bool value);
void json_write_null(struct json_writer *w, const char *key);
void json_write_open(struct json_writer *w, const char *key, char bracket);   /* '{' '[' */
void json_write_close(struct json_writer *w);
/* Closes what is open until `depth` are left (a command that stopped
 * inside an array after a failure still gives whole JSON). */
void json_write_close_to(struct json_writer *w, unsigned depth);
/* Is the innermost open value an array? (command_would's choice.) */
bool json_write_in_array(const struct json_writer *w);

/* Is `text` one whole JSON value and nothing else, with nesting to 64
 * and no raw control character in a string? */
bool json_whole(const char *text);

#endif
