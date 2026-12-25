/*
 * fuzz_kui_choose.c - the file chooser's message checks (user/wm/choose.c,
 * TK5a) under the fuzzer (tools/fuzz/kui/fuzz.mk). The desktop runs them
 * on what any program asks and on what its portal answers, and the wm
 * library on what the desktop relays: every byte comes from another
 * process.
 *
 * An input is a list of records, each [kind][size, 2 bytes][bytes]:
 *   kind 0  a path piece of exactly `size` bytes (copied to a buffer of
 *           that size, so a read past it is caught), taken into the path
 *   kind 1  is the path whole? (the first 4 bytes: the announced length)
 *   kind 2  a WM_CHOOSE (the bytes, zero-padded to the struct)
 *   kind 3  start a new path (as a ticket or a request does)
 * The path is a FILE_PATH_MAX buffer of its own. Besides the sanitizers,
 * it traps when:
 *   - a refused piece changed the path or `got`; a taken one wrote
 *     anything but its bytes at its offset, or `got` reaches past the
 *     path's last byte;
 *   - "whole" is said of a path that isn't `length` bytes, absolute,
 *     ended with '\0' there, or is refused where it is;
 *   - a request's fields are passed that a second, plainer reading of
 *     the rules (below) refuses, or the other way round - root work's
 *     (WM_CHOOSE_ROOT, TK5c; Run as root, K539) included.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "wm/choose.h"

/* The rules for a WM_CHOOSE's fields, written out again another way. */
static bool plain_text(const char *field, size_t capacity)
{
    for (size_t i = 0; i < capacity; i++) {
        if (field[i] == '\0')
            return true;
        unsigned char c = (unsigned char)field[i];
        if (c < 0x20 || c == 0x7F)
            return false;
    }
    return false;                       /* no end inside the field */
}

/* Root work (TK5c): which names, options and paths go with each action. */
static bool plain_name(const char *name, bool account)
{
    size_t n = strnlen(name, WM_CHOOSE_NAME_MAX);
    if (n == 0 || n == WM_CHOOSE_NAME_MAX || n > (account ? 31u : 63u))
        return false;
    if (account ? !(name[0] >= 'a' && name[0] <= 'z')
                : !((name[0] >= 'a' && name[0] <= 'z') || (name[0] >= '0' && name[0] <= '9')))
        return false;
    return strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-_") == n;
}

static bool plain_root(const struct wm_choose *m)
{
    if (m->types[0] != '\0' || m->option > 1)
        return false;
    if (m->action == WM_ROOT_INSTALL_APP)
        return m->name[0] == '\0' && m->option == 0 && m->path_length != 0;
    /* K539: Run new task as root - the command line is the start path. */
    if (m->action == WM_ROOT_RUN_PROGRAM)
        return m->name[0] == '\0' && m->option == 0 && m->path_length != 0;
    if (m->path_length != 0)
        return false;
    if (m->action == WM_ROOT_UNINSTALL_APP)
        return plain_name(m->name, false);
    if (m->action == WM_ROOT_CREATE_ACCOUNT)
        return m->option == 0 && plain_name(m->name, true);
    if (m->action == WM_ROOT_DELETE_ACCOUNT)
        return plain_name(m->name, true);
    return false;
}

static bool plain_fields(const struct wm_choose *m)
{
    bool root = m->mode == WM_CHOOSE_ROOT;
    if (m->mode != WM_CHOOSE_OPEN && m->mode != WM_CHOOSE_SAVE && m->mode != WM_CHOOSE_FOLDER &&
        !root)
        return false;
    if (m->reserved != 0 || (!root && (m->action | m->option)))
        return false;
    if (root && !plain_root(m))
        return false;
    if (!plain_text(m->name, sizeof m->name) || !plain_text(m->types, sizeof m->types))
        return false;
    for (const char *p = m->name; *p; p++)
        if (*p == '/')
            return false;
    if (!strcmp(m->name, ".") || !strcmp(m->name, ".."))
        return false;
    /* types: words of [a-z0-9]+ joined by single spaces, or nothing */
    size_t n = strlen(m->types);
    bool last_space = true;             /* "at the start" counts as one */
    for (size_t i = 0; i < n; i++) {
        char c = m->types[i];
        bool word = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (c == ' ') {
            if (last_space)
                return false;
            last_space = true;
        } else if (word) {
            last_space = false;
        } else {
            return false;
        }
    }
    return n == 0 || !last_space;
}

static uint16_t take16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *path = malloc(FILE_PATH_MAX);
    char *before = malloc(FILE_PATH_MAX);
    if (path == NULL || before == NULL)
        abort();
    memset(path, 0, FILE_PATH_MAX);
    uint32_t got = 0;

    size_t at = 0;
    while (at + 3 <= size) {
        uint8_t kind = data[at] & 3;
        size_t n = take16(data + at + 1);
        at += 3;
        if (n > size - at)
            n = size - at;
        const uint8_t *bytes = data + at;
        at += n;

        switch (kind) {
        case 0: {
            uint8_t *msg = malloc(n > 0 ? n : 1);
            if (msg == NULL)
                abort();
            memcpy(msg, bytes, n);
            memcpy(before, path, FILE_PATH_MAX);
            uint32_t got_before = got;
            /* Only the header's fields are read before the size is known
             * to cover them; a message too short to hold them is never
             * passed in (the callers check that first). */
            if (n < offsetof(struct wm_path_piece, bytes)) {
                free(msg);
                break;
            }
            const struct wm_path_piece *m = (const void *)msg;
            bool taken = wm_path_piece_take(m, n, path, &got);
            if (!taken) {
                if (got != got_before || memcmp(path, before, FILE_PATH_MAX) != 0)
                    abort();
            } else {
                size_t end = (size_t)m->offset + m->length;
                if (end >= FILE_PATH_MAX || got >= FILE_PATH_MAX ||
                    got != (end > got_before ? end : got_before))
                    abort();
                if (memcmp(path, before, m->offset) != 0 ||
                    memcmp(path + m->offset, m->bytes, m->length) != 0 ||
                    memcmp(path + end, before + end, FILE_PATH_MAX - end) != 0)
                    abort();
            }
            free(msg);
            break;
        }
        case 1: {
            uint32_t length = 0;
            memcpy(&length, bytes, n < 4 ? n : 4);
            memcpy(before, path, FILE_PATH_MAX);
            bool whole = wm_path_piece_whole(path, got, length);
            bool expect = length > 0 && length < FILE_PATH_MAX && got == length &&
                          before[0] == '/' && memchr(before, '\0', length) == NULL;
            if (whole != expect)
                abort();
            if (whole && (path[length] != '\0' || memcmp(path, before, length) != 0))
                abort();
            break;
        }
        case 2: {
            struct wm_choose *m = malloc(sizeof *m);
            if (m == NULL)
                abort();
            memset(m, 0, sizeof *m);
            memcpy(m, bytes, n < sizeof *m ? n : sizeof *m);
            if (wm_choose_fields_ok(m) != plain_fields(m))
                abort();
            free(m);
            break;
        }
        case 3:
            memset(path, 0, FILE_PATH_MAX);
            got = 0;
            break;
        }
    }
    free(before);
    free(path);
    return 0;
}
