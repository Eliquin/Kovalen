/*
 * reference.c - the C counter, linked into the C# counter's self-test as
 * the reference it must match (docs/CSHARP.md section 7, PLAN.md TK10).
 *
 * TK10 asks that the C# counter draws exactly the C counter's pixels with
 * the same meaning tree. The C counter is counter_view in
 * user/programs/kui_examples.h (what kuicounter runs); this file draws it
 * for a given state into a separate kui_ui, with the theme of the C# app's
 * ui, and hands back its pixels and meaning tree. The C# self-test
 * (Program.cs) then compares them byte for byte with what its own view
 * drew - on Kovalen, in the kernel test, not only on the build machine.
 *
 * Built with Kovalen's musl ($(MUSL_CC) $(KOVALEN_MUSL_CFLAGS)) and linked
 * before libkovalen-musl.a (Kovalen.Kui.props, KovalenNativeObjects).
 */
#include <errno.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "kui/kui.h"
#include "programs/kui_examples.h"

/* Draws the C counter with count and timer at width x height into pixels
 * (width * height of them), its meaning tree into meaning (NUL-terminated,
 * at most meaning_size bytes; *meaning_length the whole length, which may
 * be more). The theme is like_ui's (the C# app's ui). 0, or -errno. */
int cscounter_reference(const kui_ui *like_ui, int32_t count, int32_t timer, int32_t width,
                        int32_t height, uint32_t *pixels, char *meaning, size_t meaning_size,
                        size_t *meaning_length)
{
    if (like_ui == NULL || pixels == NULL || meaning == NULL || meaning_size == 0 ||
        meaning_length == NULL || width < 1 || height < 1 || width > 2048 || height > 2048)
        return -EINVAL;
    kui_ui *ui = NULL;
    int r = kui_create(NULL, &ui);
    if (r != 0)
        return r;
    kui_set_theme(ui, kui_get_theme(like_ui));
    struct counter c = { .count = count, .timer = timer };
    kui_begin(ui, width, height);
    counter_view(ui, &c, NULL);
    r = kui_end(ui);
    if (r == 0) {
        struct gfx_surface s;
        memset(pixels, 0, (size_t)width * (size_t)height * sizeof *pixels);
        if (!gfx_surface_init(&s, pixels, width, height, width)) {
            r = -EINVAL;
        } else {
            kui_paint(ui, &s, true);
            *meaning_length = kui_meaning(ui, meaning, meaning_size);
        }
    }
    kui_destroy(ui);
    return r;
}
