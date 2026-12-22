/*
 * contacts_test.c - the Contacts sample app (apps/contacts, TK8b) on the
 * build machine, under AddressSanitizer and UndefinedBehaviorSanitizer:
 * its own self-test (selftest.c) exactly as `contacts --selftest` runs it
 * on Kovalen - the model, the window headless with its tasks on real
 * threads, the file on this machine's disk - and the reference pictures,
 * hashed as golden.h does (the same numbers as on Kovalen), saved as
 * BMPs in --out DIR.
 *
 *   contacts_test FONTS.kfp LIGHT.theme TMPDIR [--out DIR]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../apps/contacts/app.h"
#include "gfx/bmp.h"

bool kui_host_fonts(const char *path);

static const char *out_dir;

/* golden.h's hash: FNV-1a over every pixel's four bytes, lowest first */
static uint64_t hash(const struct gfx_surface *s)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (int32_t y = 0; y < s->height; y++) {
        const uint32_t *row = s->pixels + (size_t)y * (size_t)s->stride;
        for (int32_t x = 0; x < s->width; x++)
            for (int i = 0; i < 4; i++) {
                h ^= (row[x] >> (8 * i)) & 0xFF;
                h *= 0x100000001b3ull;
            }
    }
    return h;
}

static int picture(const char *name, const struct gfx_surface *s, uint64_t expected)
{
    uint64_t got = hash(s);
    if (out_dir != NULL) {
        char path[512];
        snprintf(path, sizeof path, "%s/contacts-%s.bmp", out_dir, name);
        size_t size = gfx_bmp_encoded_size(s->width, s->height, false);
        uint8_t *data = size > 0 ? malloc(size) : NULL;
        int64_t made = data != NULL ? gfx_bmp_encode(s, gfx_surface_rect(s), false, data, size) : -1;
        FILE *f = made > 0 ? fopen(path, "wb") : NULL;
        if (f == NULL || fwrite(data, 1, (size_t)made, f) != (size_t)made)
            printf("contacts_test: %s not saved\n", path);
        if (f != NULL)
            fclose(f);
        free(data);
    }
    if (got != expected) {
        printf("contacts golden %s: 0x%016llxull, expected 0x%016llxull\n", name,
               (unsigned long long)got, (unsigned long long)expected);
        return -1;
    }
    return 0;
}

static char *read_all(const char *path, size_t *length)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (buf != NULL && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf != NULL)
        *length = (size_t)n;
    return buf;
}

int main(int argc, char **argv)
{
    if (argc != 4 && !(argc == 6 && strcmp(argv[4], "--out") == 0)) {
        fprintf(stderr, "usage: contacts_test FONTS.kfp LIGHT.theme TMPDIR [--out DIR]\n");
        return 2;
    }
    if (argc == 6)
        out_dir = argv[5];
    static struct kui_theme light;
    size_t n = 0;
    char *text = read_all(argv[2], &n);
    struct kui_theme_error e;
    if (!kui_host_fonts(argv[1]) || text == NULL || kui_theme_parse(text, n, NULL, &light, &e) != 0) {
        fprintf(stderr, "contacts_test: can't read the fonts or the light theme\n");
        free(text);
        return 2;
    }
    free(text);
    int failed = contacts_selftest(&light, picture, argv[3]);
    return failed == 0 ? 0 : 1;
}
