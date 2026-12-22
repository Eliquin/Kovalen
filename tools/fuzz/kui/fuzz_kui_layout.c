/*
 * fuzz_kui_layout.c - Kovalen UI's layout files (user/kui/xml.c,
 * layoutfile.c; kui.h "layout files") under the fuzzer (tools/fuzz/kui/
 * fuzz.mk). A layout file is outside input - an app's package, a
 * designer's save - so every byte string must be refused cleanly or give
 * a layout that keeps the format's promises.
 *
 * Besides the sanitizers (the input is an exact-size copy, so a read one
 * byte past it is caught), it traps when:
 *   - a refusal gives a layout, or no message, or a message that isn't a
 *     NUL-ended string;
 *   - an accepted file can't be saved, its save can't be loaded, or that
 *     load saves to other bytes (the canonical form is a fixed point);
 *   - the same input gives a different answer the second time;
 *   - describing it (installed in a ui, every binding answered from the
 *     input's own bytes, slots filled) fails in kui_end for anything but a
 *     class the file names and doesn't define, or drawing it isn't clean.
 * Runs from the repository's top folder (it reads res/fonts).
 */
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kui/kui.h"

bool kui_host_fonts(const char *path);

static uint32_t pixels[320 * 240];

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc;
    (void)argv;
    if (!kui_host_fonts("res/fonts/fonts.kfp")) {
        fprintf(stderr, "fuzz-kui-layout: run from the top folder (res/fonts)\n");
        exit(2);
    }
    return 0;
}

struct values {
    const uint8_t *data;
    size_t size, at;
};

static uint8_t next(struct values *v)
{
    uint8_t b = v->size > 0 ? v->data[v->at % v->size] : 0;
    v->at++;
    return b;
}

static const char *text_of(void *user, const char *name)
{
    struct values *v = user;
    static const char *const texts[] = { "", "x", "Hello", "\xE2\x86\x92 arrow", "{not}" };
    uint8_t b = next(v);
    (void)name;
    return b == 0xFF ? NULL : texts[b % 5];
}

static bool number_of(void *user, const char *name, int64_t *value)
{
    struct values *v = user;
    (void)name;
    uint8_t b = next(v);
    if (b == 0xFF)
        return false;
    static const int64_t numbers[] = { 0, 1, -1, 7, 255, 65536, INT32_MAX, INT32_MIN,
                                       (int64_t)1 << 40, -((int64_t)1 << 40) };
    *value = numbers[b % 10];
    return true;
}

static void slot_of(void *user, kui_ui *ui, const char *name)
{
    struct values *v = user;
    if (next(v) & 1)
        kui_text(ui, name);
    else
        kui_button(ui, "Slot", KUI_KEY("slot"), .msg = 1);
}

static const struct kui_layout_msg msgs[] = { { "go", 1 }, { "add", 2 }, { "close", 3 } };

static void describe(kui_layout *l, const uint8_t *data, size_t size)
{
    kui_ui *ui = NULL;
    if (kui_create(NULL, &ui) != 0)
        abort();
    struct values v = { .data = data, .size = size };
    (void)kui_layout_install(ui, l);    /* may refuse: a class twice is fine */
    struct kui_layout_binding b = { .size = sizeof b, .msgs = msgs, .msg_count = 3, .user = &v,
                                    .text = text_of, .number = number_of, .slot = slot_of };
    struct gfx_surface s;
    if (!gfx_surface_init(&s, pixels, 320, 240, 320))
        abort();
    for (int frame = 0; frame < 2; frame++) {
        kui_begin(ui, 320, 240);
        int r = kui_layout_view(ui, l, &b);
        if (r != 0 && r != -ENOENT)
            abort();
        /* a loaded layout is one kui can describe: never too deep, an id
         * twice or a bad description; only an unknown class (the
         * program's to add) may be missing */
        r = kui_end(ui);
        if (r != 0 && r != -ENOENT) {
            fprintf(stderr, "kui_end: %d\n", r);
            abort();
        }
        kui_paint(ui, &s, frame == 0);
    }
    char meaning[2048];
    kui_meaning(ui, meaning, sizeof meaning);
    kui_destroy(ui);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *copy = malloc(size > 0 ? size : 1);
    if (copy == NULL)
        abort();
    memcpy(copy, data, size);
    kui_layout *l = (kui_layout *)1;
    struct kui_layout_error e;
    memset(&e, 0x5A, sizeof e);
    int r = kui_layout_load(copy, size, &l, &e);
    if (r < 0) {
        if (l != NULL || e.message[0] == '\0' ||
            memchr(e.message, '\0', sizeof e.message) == NULL)
            abort();
        kui_layout *again = NULL;
        if (kui_layout_load(copy, size, &again, NULL) != r)
            abort();
        free(copy);
        return 0;
    }
    if (r != 0 || l == NULL)
        abort();
    char *one = NULL, *two = NULL;
    size_t n1 = 0, n2 = 0;
    kui_layout *l2 = NULL;
    if (kui_layout_save(l, &one, &n1) != 0 || kui_layout_load(one, n1, &l2, &e) != 0 ||
        kui_layout_save(l2, &two, &n2) != 0 || n1 != n2 || memcmp(one, two, n1) != 0) {
        fprintf(stderr, "not a fixed point:\n%s\n---\n%s\n", one, two);
        abort();
    }
    describe(l, data, size);
    /* TK8c: previewed without an app - a sample for every name, slots as
     * placeholders - it draws or is refused cleanly, never faults */
    {
        static uint32_t pixels[96 * 64];
        struct gfx_surface s;
        static const struct kui_preview_sample samples[] = {
            { "count", "3" }, { "nothing", "true" }, { "name", "x" }, { "on", "false" },
        };
        char missing[128];
        struct kui_preview p = { .size = sizeof p, .samples = samples, .sample_count = 4,
                                 .scale = size % 2 ? 150 : 100, .missing = missing,
                                 .missing_size = sizeof missing };
        if (gfx_surface_init(&s, pixels, 96, 64, 96)) {
            int pr = kui_layout_preview(l, &p, &s);
            if (pr > 0 || memchr(missing, 0, sizeof missing) == NULL)
                abort();
        }
    }
    free(one);
    free(two);
    kui_layout_free(l2);
    kui_layout_free(l);
    free(copy);
    return 0;
}
