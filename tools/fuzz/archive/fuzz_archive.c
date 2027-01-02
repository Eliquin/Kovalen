/*
 * fuzz_archive.c - Kondensar's readers (user/lib/kondensar) under the
 * fuzzer: built once per target with FUZZ_KIND
 *
 *   0 zip, 1 tar, 2 gzip  the input is an archive: opened from memory
 *                         (the format told by its content, as always),
 *                         listed, built into Kondensar's window tree
 *                         (user/programs/kondensar-app/tree.c: hostile
 *                         names, audit 18 H1), tested, each entry read,
 *                         and a dry-run extraction planned (names,
 *                         limits, space)
 *   3 inflate             the input is raw DEFLATE: inflated to the end
 *
 * The three archive targets run the same code; their seeds differ, so
 * each starts deep in its own format. The limits are small, so that a
 * bomb is refused in milliseconds instead of being unpacked.
 */
#include "kz_internal.h"
#include "tree.h"
#include <sys/stat.h>

#ifndef FUZZ_KIND
#define FUZZ_KIND 0
#endif

static uint8_t scratch[1 << 16];

static void fuzz_archive(const uint8_t *data, size_t size)
{
    struct kz_open_options oo;
    kz_open_options_default(&oo);
    oo.limits.max_total_bytes = 8u << 20;
    oo.limits.max_entries = 2000;
    oo.limits.max_ratio = 200;
    oo.limits.ratio_from_bytes = 64 * 1024;
    kz_archive *a;
    struct kz_result r;
    if (kz_open_memory(data, size, "fuzz", &oo, &a, &r) != KZ_OK)
        return;
    size_t count = kz_entry_count(a);
    for (size_t i = 0; i < count; i++) {
        const struct kz_entry *e = kz_entry_at(a, i);
        if (kz_find(a, e->name) < 0)
            __builtin_trap();               /* every listed name is found */
        char why[96];
        kz_check_name(e->name, why, sizeof why);
    }
    /* The window's tree of the same entries: it must finish (the driver's
     * time limit catches a spin) and stay consistent. */
    const struct kz_entry **list = malloc((count ? count : 1) * sizeof *list);
    if (list != NULL) {
        for (size_t i = 0; i < count; i++)
            list[i] = kz_entry_at(a, i);
        struct tree t;
        if (tree_build(&t, list, count) == 0) {
            if (t.count == 0 || t.files > count || t.row_count >= t.count)
                __builtin_trap();
            for (size_t k = 1; k < t.count; k++)
                if (t.nodes[k].parent < 0 || (size_t)t.nodes[k].parent >= k)
                    __builtin_trap();       /* parents come first */
            if (t.count > 1)
                t.nodes[t.nodes[0].first_child].selected = true;
            size_t *taken = NULL, n = 0;
            tree_selected_entries(&t, count, &taken, &n);
            free(taken);
            tree_free(&t);
        }
        free(list);
    }
    kz_test(a, NULL, 0, &oo.limits, NULL, &r);
    for (size_t i = 0; i < count && i < 16; i++) {
        size_t length;
        kz_read_entry(a, i, scratch, sizeof scratch, true, &length, &r);
        if (length > sizeof scratch)
            __builtin_trap();
    }
    struct kz_extract_options xo;
    kz_extract_options_default(&xo);
    xo.limits = oo.limits;
    xo.dry_run = true;
    xo.skip_problems = (size & 1) != 0;
    kz_extract(a, "build/fuzz/archive-target", NULL, 0, &xo, &r);
    kz_close(a);
}

static void fuzz_inflate(const uint8_t *data, size_t size)
{
    struct kz_source s = { .handle = -1, .memory = data, .size = size, .name = "fuzz" };
    struct kz_reader rd;
    struct kz_result r;
    kz_result_clear(&r);
    if (kz_reader_init(&rd, &s, 0, size, &r) != KZ_OK)
        return;
    struct kz_inflate *z = kz_inflate_new(&rd);
    if (z != NULL) {
        uint64_t total = 0;
        for (;;) {
            size_t got = 0;
            if (kz_stream_read(kz_inflate_stream(z), scratch, sizeof scratch, &got, &r) != KZ_OK ||
                got == 0)
                break;
            if (got > sizeof scratch)
                __builtin_trap();
            total += got;
            if (total > (1u << 20))
                break;                      /* a bomb: enough of it */
        }
        kz_inflate_free(z);
    }
    kz_reader_free(&rd);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static bool ready;
    if (!ready) {
        mkdir("build/fuzz", 0755);
        mkdir("build/fuzz/archive-target", 0755);
        ready = true;
    }
    if (FUZZ_KIND == 3)
        fuzz_inflate(data, size);
    else
        fuzz_archive(data, size);
    return 0;
}
