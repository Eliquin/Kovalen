/*
 * golden.c - reference pictures for the apps' self-tests (golden.h says
 * what and why). Built into the native user library and, for musl
 * programs, into the bridge.
 */
#include "kovalen.h"
#include "golden.h"
#include "gfx/bmp.h"

static const char *output_folder;

uint64_t golden_hash(const struct gfx_surface *s)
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

void golden_set_output(const char *folder)
{
    output_folder = folder;
}

bool golden_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "--golden-out") != 0 || *i + 1 >= argc || argv[*i + 1][0] == '\0')
        return false;
    golden_set_output(argv[*i + 1]);
    (*i)++;
    return true;
}

static bool word_ok(const char *w)
{
    if (w == NULL || w[0] == '\0' || strlen(w) > 40)
        return false;
    for (const char *p = w; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '-'))
            return false;
    return true;
}

/* APP-NAME.bmp in the output folder, through gfx's own BMP writer (24-bit:
 * the pictures are opaque; the hash, not the file, is the reference). */
static int save(const char *app, const char *name, const struct gfx_surface *s)
{
    char path[256];
    /* (long): Kovalen's snprintf returns a size_t, musl's an int. */
    long n = (long)snprintf(path, sizeof path, "%s/%s-%s.bmp", output_folder, app, name);
    if (n < 0 || (size_t)n >= sizeof path)
        return -ENAMETOOLONG;
    size_t size = gfx_bmp_encoded_size(s->width, s->height, false);
    if (size == 0)
        return -EINVAL;
    uint8_t *data = malloc(size);
    if (data == NULL)
        return -ENOMEM;
    int64_t made = gfx_bmp_encode(s, gfx_surface_rect(s), false, data, size);
    int err = made < 0 ? -EINVAL : dir_create(output_folder);
    if (err == -EEXIST)
        err = 0;
    int f = err < 0 ? err : file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (f >= 0) {
        long w = file_write(f, data, (size_t)made);
        int closed = handle_close(f);
        err = w < 0 ? (int)w : w != made ? -EIO : closed;
    } else {
        err = f;
    }
    free(data);
    return err < 0 ? err : 0;
}

int golden_check(const char *app, const char *name, const struct gfx_surface *s,
                 uint64_t expected)
{
    if (!word_ok(app) || !word_ok(name) || s == NULL || s->pixels == NULL) {
        printf("golden: bad picture name or surface\n");
        return -1;
    }
    uint64_t got = golden_hash(s);
    int result = 0;
    if (got != expected) {
        printf("%s golden %s: 0x%016llx, expected 0x%016llx\n", app, name,
               (unsigned long long)got, (unsigned long long)expected);
        result = -1;
    }
    if (output_folder != NULL) {
        int err = save(app, name, s);
        if (err < 0) {
            printf("%s golden %s: can't save the picture in %s: %s\n", app, name,
                   output_folder, error_name(-err));
            result = -1;
        }
    }
    return result;
}
