/*
 * kuitest.c - Kovalen UI's core checked on Kovalen itself (run by the
 * kernel test src/proc/kuitest_test.c; test-only, not on the user's
 * stick).
 *
 *   kuitest --selftest [--golden-out FOLDER]
 *
 * Reads the shipped themes (/res/themes/dark.theme, light.theme) - they
 * must parse, and dark.theme must equal the theme built into the toolkit
 * - then draws the sample window and the controls scene (kuitest_sample.h)
 * in both themes at 100% and 150% with the fonts from /res/fonts, and
 * compares each picture
 * with the reference hash the host test checks too. So the same pixels
 * come out of the toolkit compiled for Kovalen, with Kovalen's font
 * loader, as on the build machine. Exit code: the number of failed
 * checks (0: all passed); 2 for a usage error.
 */
#include "kovalen.h"
#include "golden.h"
#include "gfx/system.h"
#include "programs/kuitest_sample.h"

static int failures;

static void fail(const char *what, int error)
{
    printf("kuitest: FAIL %s (%d)\n", what, error);
    failures++;
}

static bool load_theme(const char *path, struct kui_theme *out)
{
    uint8_t *data = NULL;
    size_t size = 0;
    int e = gfx_file_read_all(path, KUI_THEME_FILE_MAX, &data, &size);
    if (e < 0) {
        fail(path, e);
        return false;
    }
    struct kui_theme_error err;
    e = kui_theme_parse((const char *)data, size, NULL, out, &err);
    memory_unmap(data);                 /* gfx_file_read_all's memory */
    if (e < 0) {
        printf("kuitest: %s: line %u: %s\n", path, (unsigned)err.line, err.message);
        fail(path, e);
        return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    bool selftest = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0)
            selftest = true;
        else if (!golden_option(argc, argv, &i)) {
            printf("usage: kuitest --selftest [--golden-out FOLDER]\n");
            return 2;
        }
    }
    if (!selftest) {
        printf("usage: kuitest --selftest [--golden-out FOLDER]\n");
        return 2;
    }

    struct kui_theme dark, light;
    bool have_dark = load_theme("/res/themes/dark.theme", &dark);
    bool have_light = load_theme("/res/themes/light.theme", &light);
    if (have_dark && memcmp(&dark, kui_theme_builtin(), sizeof dark) != 0)
        fail("dark.theme differs from the built-in theme", 0);
    /* TK9: the shipped high-contrast file is the one compiled in */
    struct kui_theme contrast;
    if (load_theme("/res/themes/high-contrast.theme", &contrast) &&
        memcmp(&contrast, kui_theme_builtin_high_contrast(), sizeof contrast) != 0)
        fail("high-contrast.theme differs from the built-in theme", 0);
    if (!have_dark || !have_light)
        return failures;

    for (size_t g = 0; g < SAMPLE_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_goldens[g];
        kui_ui *ui = NULL;
        int e = kui_create(NULL, &ui);
        if (e < 0) {
            fail("kui_create", e);
            continue;
        }
        struct sample state;
        int32_t w, h;
        e = sample_golden_scene(ui, &state, gold->light ? &light : &dark, gold->scale, &w, &h);
        if (e < 0)
            fail(gold->name, e);
        struct gfx_surface s;
        e = gfx_surface_alloc(&s, w, h);
        if (e < 0) {
            fail("gfx_surface_alloc", e);
        } else {
            kui_paint(ui, &s, true);
            if (golden_check("kuitest", gold->name, &s, gold->hash) < 0)
                failures++;
            gfx_surface_free(&s);
        }
        kui_destroy(ui);
    }
    /* TK2a: the controls and styles scene */
    for (size_t g = 0; g < SAMPLE_CONTROL_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_control_goldens[g];
        kui_ui *ui = NULL;
        int e = kui_create(NULL, &ui);
        if (e < 0) {
            fail("kui_create", e);
            continue;
        }
        int32_t w = 0, h = 0;
        e = sample_controls_scene(ui, gold->light ? &light : &dark, gold->scale, &w, &h);
        if (e < 0) {
            fail(gold->name, e);
            kui_destroy(ui);
            continue;
        }
        struct gfx_surface s;
        e = gfx_surface_alloc(&s, w, h);
        if (e < 0) {
            fail("gfx_surface_alloc", e);
        } else {
            kui_paint(ui, &s, true);
            if (golden_check("kuitest", gold->name, &s, gold->hash) < 0)
                failures++;
            gfx_surface_free(&s);
        }
        kui_destroy(ui);
    }
    /* TK2b: the simple controls */
    struct gfx_surface picture;
    sample_picture(&picture);
    for (size_t g = 0; g < SAMPLE_WIDGET_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_widget_goldens[g];
        kui_ui *ui = NULL;
        int e = kui_create(NULL, &ui);
        if (e < 0) {
            fail("kui_create", e);
            continue;
        }
        int32_t w = 0, h = 0;
        e = sample_widgets_scene(ui, gold->light ? &light : &dark, gold->scale, &picture, &w, &h);
        if (e < 0) {
            fail(gold->name, e);
            kui_destroy(ui);
            continue;
        }
        struct gfx_surface s;
        e = gfx_surface_alloc(&s, w, h);
        if (e < 0) {
            fail("gfx_surface_alloc", e);
        } else {
            kui_paint(ui, &s, true);
            if (golden_check("kuitest", gold->name, &s, gold->hash) < 0)
                failures++;
            gfx_surface_free(&s);
        }
        kui_destroy(ui);
    }
    /* TK2c: text */
    for (size_t g = 0; g < SAMPLE_TEXT_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_text_goldens[g];
        kui_ui *ui = NULL;
        int e = kui_create(NULL, &ui);
        if (e < 0) {
            fail("kui_create", e);
            continue;
        }
        int32_t w = 0, h = 0;
        e = sample_text_scene(ui, gold->light ? &light : &dark, gold->scale, &w, &h);
        if (e < 0) {
            fail(gold->name, e);
            kui_destroy(ui);
            continue;
        }
        struct gfx_surface s;
        e = gfx_surface_alloc(&s, w, h);
        if (e < 0) {
            fail("gfx_surface_alloc", e);
        } else {
            kui_paint(ui, &s, true);
            if (golden_check("kuitest", gold->name, &s, gold->hash) < 0)
                failures++;
            gfx_surface_free(&s);
        }
        kui_destroy(ui);
    }
    /* TK2d: lists */
    for (size_t g = 0; g < SAMPLE_LIST_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_list_goldens[g];
        kui_ui *ui = NULL;
        int e = kui_create(NULL, &ui);
        if (e < 0) {
            fail("kui_create", e);
            continue;
        }
        int32_t w = 0, h = 0;
        e = sample_lists_scene(ui, gold->light ? &light : &dark, gold->scale, &picture, &w, &h);
        if (e < 0) {
            fail(gold->name, e);
            kui_destroy(ui);
            continue;
        }
        struct gfx_surface s;
        e = gfx_surface_alloc(&s, w, h);
        if (e < 0) {
            fail("gfx_surface_alloc", e);
        } else {
            kui_paint(ui, &s, true);
            if (golden_check("kuitest", gold->name, &s, gold->hash) < 0)
                failures++;
            gfx_surface_free(&s);
        }
        kui_destroy(ui);
    }
    /* TK2e: pop-ups and bars */
    for (size_t g = 0; g < SAMPLE_SHELL_GOLDENS; g++) {
        const struct sample_shell_golden *gold = &sample_shell_goldens[g];
        kui_ui *ui = NULL;
        int e = kui_create(NULL, &ui);
        if (e < 0) {
            fail("kui_create", e);
            continue;
        }
        int32_t w = 0, h = 0;
        e = sample_shell_scene(ui, gold->light ? &light : &dark, gold->scale, gold->state, &w,
                               &h);
        if (e < 0) {
            fail(gold->name, e);
            kui_destroy(ui);
            continue;
        }
        struct gfx_surface s;
        e = gfx_surface_alloc(&s, w, h);
        if (e < 0) {
            fail("gfx_surface_alloc", e);
        } else {
            kui_paint(ui, &s, true);
            if (golden_check("kuitest", gold->name, &s, gold->hash) < 0)
                failures++;
            gfx_surface_free(&s);
        }
        kui_destroy(ui);
    }
    /* TK2f: layout and feedback */
    for (size_t g = 0; g < SAMPLE_LAYOUT_GOLDENS; g++) {
        const struct sample_layout_golden *gold = &sample_layout_goldens[g];
        kui_ui *ui = NULL;
        int e = kui_create(NULL, &ui);
        if (e < 0) {
            fail("kui_create", e);
            continue;
        }
        int32_t w = 0, h = 0;
        e = sample_layout_scene(ui, gold->light ? &light : &dark, gold->scale, gold->state,
                                &picture, &w, &h);
        if (e < 0) {
            fail(gold->name, e);
            kui_destroy(ui);
            continue;
        }
        struct gfx_surface s;
        e = gfx_surface_alloc(&s, w, h);
        if (e < 0) {
            fail("gfx_surface_alloc", e);
        } else {
            kui_paint(ui, &s, true);
            if (golden_check("kuitest", gold->name, &s, gold->hash) < 0)
                failures++;
            gfx_surface_free(&s);
        }
        kui_destroy(ui);
    }
    /* TK2g: choosing values */
    for (size_t g = 0; g < SAMPLE_CHOOSE_GOLDENS; g++) {
        const struct sample_choose_golden *gold = &sample_choose_goldens[g];
        kui_ui *ui = NULL;
        int e = kui_create(NULL, &ui);
        if (e < 0) {
            fail("kui_create", e);
            continue;
        }
        int32_t w = 0, h = 0;
        e = sample_choose_scene(ui, gold->light ? &light : &dark, gold->scale, gold->state, &w,
                                &h);
        if (e < 0) {
            fail(gold->name, e);
            kui_destroy(ui);
            continue;
        }
        struct gfx_surface s;
        e = gfx_surface_alloc(&s, w, h);
        if (e < 0) {
            fail("gfx_surface_alloc", e);
        } else {
            kui_paint(ui, &s, true);
            if (golden_check("kuitest", gold->name, &s, gold->hash) < 0)
                failures++;
            gfx_surface_free(&s);
        }
        kui_destroy(ui);
    }
    /* TK9: every scene in high contrast */
    for (size_t g = 0; g < SAMPLE_CONTRAST_GOLDENS; g++) {
        const struct sample_contrast_golden *gold = &sample_contrast_goldens[g];
        kui_ui *ui = NULL;
        int e = kui_create(NULL, &ui);
        if (e < 0) {
            fail("kui_create", e);
            continue;
        }
        struct sample state;
        int32_t w = 0, h = 0;
        e = sample_contrast_scene(ui, &state, gold, &picture, &w, &h);
        if (e < 0) {
            fail(gold->name, e);
            kui_destroy(ui);
            continue;
        }
        struct gfx_surface s;
        e = gfx_surface_alloc(&s, w, h);
        if (e < 0) {
            fail("gfx_surface_alloc", e);
        } else {
            kui_paint(ui, &s, true);
            if (golden_check("kuitest", gold->name, &s, gold->hash) < 0)
                failures++;
            gfx_surface_free(&s);
        }
        kui_destroy(ui);
    }
    if (failures == 0)
        printf("kuitest: all checks passed (%u pictures)\n",
               (unsigned)(SAMPLE_GOLDENS + SAMPLE_CONTROL_GOLDENS + SAMPLE_WIDGET_GOLDENS +
                          SAMPLE_TEXT_GOLDENS + SAMPLE_LIST_GOLDENS + SAMPLE_SHELL_GOLDENS +
                          SAMPLE_LAYOUT_GOLDENS + SAMPLE_CHOOSE_GOLDENS +
                          SAMPLE_CONTRAST_GOLDENS));
    return failures;
}
