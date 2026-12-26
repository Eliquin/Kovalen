/*
 * fuzz_shortcut.c - a shortcut file's text (user/fileops/shortcut_text.c)
 * with hostile bytes: a shortcut can come from any USB stick, download or
 * archive. Whatever the bytes, shortcut_parse stays inside them (the
 * input is copied into an exact-size buffer: AddressSanitizer sees one
 * byte past it), and when it accepts them the target it gives is one
 * shortcut_target_ok accepts, and writing it out and reading it back
 * gives the same target. A refusal leaves no target behind.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "fileops/shortcut_text.h"

#define MUST(c) do { if (!(c)) abort(); } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *copy = malloc(size > 0 ? size : 1);
    MUST(copy != NULL);
    memcpy(copy, data, size);
    struct shortcut s;
    int r = shortcut_parse(copy, size, &s);
    if (r == 0) {
        MUST(shortcut_target_ok(s.target));
        char text[SHORTCUT_MAX_BYTES];
        int n = shortcut_format(s.target, text, sizeof text);
        MUST(n > 0 && (size_t)n < sizeof text);
        struct shortcut again;
        MUST(shortcut_parse(text, (size_t)n, &again) == 0);
        MUST(strcmp(again.target, s.target) == 0);
    } else {
        MUST(r < 0 && s.target[0] == '\0');
    }
    /* The name side, on the same bytes as a name. */
    char name[300], shown[300];
    size_t n = size < sizeof name - 1 ? size : sizeof name - 1;
    memcpy(name, data, n);
    name[n] = '\0';
    shortcut_display_name(name, shown, sizeof shown);
    MUST(strlen(shown) <= strlen(name));
    (void)name_is_shortcut(name);
    (void)shortcut_target_ok(name);
    free(copy);
    return 0;
}
