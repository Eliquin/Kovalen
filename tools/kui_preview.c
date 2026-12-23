/*
 * kui_preview.c - a layout file drawn without its app (TK8c; TOOLKIT.md
 * section 6c): the designer's preview, on the build machine, until the
 * Kovalen IDE has its own.
 *
 *   build/host/kui-preview FILE.xml OUT.bmp [--light] [--scale PERCENT]
 *                          [--size WxH] [--set NAME=VALUE]...
 *
 * Run from the repository's top folder (it reads res/fonts and
 * res/themes). The file is read as the untrusted input it is
 * (kui_layout_load); no app code runs (kui_layout_preview): --set gives
 * the bound values, and slots are drawn as placeholders. Names the file
 * binds that got no value are listed, so the designer knows what the
 * picture left as the file's own.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kui/kui.h"
#include "gfx/bmp.h"

bool kui_host_fonts(const char *path);

#define MAX_SETS 64

static char *read_all(const char *path, size_t *length, size_t max)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    char *buf = malloc(max + 1);
    size_t n = buf != NULL ? fread(buf, 1, max + 1, f) : 0;
    bool bad = ferror(f) || n > max;
    fclose(f);
    if (buf == NULL || bad) {
        free(buf);
        return NULL;
    }
    *length = n;
    return buf;
}

static int usage(void)
{
    fprintf(stderr, "usage: kui-preview FILE.xml OUT.bmp [--light] [--scale PERCENT] "
                    "[--size WxH] [--set NAME=VALUE]...\n");
    return 2;
}

int main(int argc, char **argv)
{
    if (argc < 3)
        return usage();
    bool light = false;
    unsigned scale = 100, width = 640, height = 400;
    static struct kui_preview_sample sets[MAX_SETS];
    uint32_t set_count = 0;
    for (int i = 3; i < argc; i++) {
        char extra;
        if (strcmp(argv[i], "--light") == 0)
            light = true;
        else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc &&
                 sscanf(argv[i + 1], "%u%c", &scale, &extra) == 1)
            i++;
        else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc &&
                 sscanf(argv[i + 1], "%ux%u%c", &width, &height, &extra) == 2 &&
                 width > 0 && height > 0 && width <= 8192 && height <= 8192)
            i++;
        else if (strcmp(argv[i], "--set") == 0 && i + 1 < argc && set_count < MAX_SETS &&
                 strchr(argv[i + 1], '=') != NULL) {
            char *eq = strchr(argv[++i], '=');
            *eq = '\0';
            sets[set_count].name = argv[i];
            sets[set_count++].value = eq + 1;
        } else
            return usage();
    }
    if (!kui_host_fonts("res/fonts/fonts.kfp")) {
        fprintf(stderr, "kui-preview: can't read res/fonts/fonts.kfp (run from the top folder)\n");
        return 1;
    }
    static struct kui_theme theme;
    if (light) {
        size_t n = 0;
        char *t = read_all("res/themes/light.theme", &n, 1u << 20);
        struct kui_theme_error te;
        int r = t != NULL ? kui_theme_parse(t, n, NULL, &theme, &te) : -1;
        free(t);
        if (r != 0) {
            fprintf(stderr, "kui-preview: can't read res/themes/light.theme\n");
            return 1;
        }
    }
    size_t length = 0;
    char *text = read_all(argv[1], &length, KUI_LAYOUT_FILE_MAX);
    if (text == NULL) {
        fprintf(stderr, "kui-preview: can't read %s (or it is over %u bytes)\n", argv[1],
                KUI_LAYOUT_FILE_MAX);
        return 1;
    }
    kui_layout *layout = NULL;
    struct kui_layout_error e;
    int r = kui_layout_load(text, length, &layout, &e);
    free(text);
    if (r != 0) {
        fprintf(stderr, "%s:%u: %s\n", argv[1], e.line, e.message);
        return 1;
    }
    uint32_t *pixels = calloc((size_t)width * height, sizeof *pixels);
    struct gfx_surface s;
    if (pixels == NULL || !gfx_surface_init(&s, pixels, (int32_t)width, (int32_t)height,
                                            (int32_t)width)) {
        fprintf(stderr, "kui-preview: no memory for %ux%u\n", width, height);
        kui_layout_free(layout);
        free(pixels);
        return 1;
    }
    char missing[1024];
    struct kui_preview p = { .size = sizeof p, .theme = light ? &theme : NULL, .scale = scale,
                             .samples = sets, .sample_count = set_count, .missing = missing,
                             .missing_size = sizeof missing };
    r = kui_layout_preview(layout, &p, &s);
    kui_layout_free(layout);
    if (r != 0) {
        fprintf(stderr, "kui-preview: the preview failed (%d)\n", r);
        free(pixels);
        return 1;
    }
    if (missing[0] != '\0')
        printf("kui-preview: no value given for: %s (the file's own is shown)\n", missing);
    size_t size = gfx_bmp_encoded_size(s.width, s.height, false);
    uint8_t *bmp = size > 0 ? malloc(size) : NULL;
    int64_t made = bmp != NULL ? gfx_bmp_encode(&s, gfx_surface_rect(&s), false, bmp, size) : -1;
    FILE *f = made > 0 ? fopen(argv[2], "wb") : NULL;
    bool ok = f != NULL && fwrite(bmp, 1, (size_t)made, f) == (size_t)made;
    if (f != NULL && fclose(f) != 0)
        ok = false;
    free(bmp);
    free(pixels);
    if (!ok) {
        fprintf(stderr, "kui-preview: can't write %s\n", argv[2]);
        return 1;
    }
    printf("kui-preview: %s drawn into %s (%ux%u, %u%%%s)\n", argv[1], argv[2], width, height,
           scale, light ? ", light" : "");
    return 0;
}
