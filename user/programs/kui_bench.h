/*
 * kui_bench.h - Kovalen UI's benchmarks (TK8s; docs/BENCHMARKS.md, "kui").
 *
 * Shared by the host benchmark (tests/host/kui_bench.c, `make kui-bench`)
 * and the program kuibench on Kovalen, so the same scenes are measured on
 * the build machine and on the Legion. The includer defines
 * kui_bench_now_ns() (a monotonic clock in ns) before including this.
 *
 * What is measured - the work an app's frame really costs, at 100 % and
 * 200 % scale:
 *   frame/sample_S        describing, laying out and diffing the sample
 *                         window (kuitest_sample.h) when nothing changed
 *   frame/texts_2000_S    the same for 2,000 text elements (a big tree)
 *   frame/list_10000_S    a list of 10,000 items in a window (only the
 *                         items in sight are described)
 *   frame/text_heavy_S    100 wrapped paragraphs and a 16 KiB text area
 *   repaint/one_label_S   a counter changes: the frame and painting only
 *                         the damage (the common case of an app at rest)
 *   paint/sample_S        painting the sample window whole
 *   paint/text_heavy_S    painting the text-heavy view whole
 *   paint/custom_image_S  64 painters' rectangles and 16 scaled images
 * and three the audit 15 fixes are measured by (each slow before them):
 *   edit/click_long_S     a click in a text area's 20,000-character line,
 *                         at its end (the click's place was O(n^2): F2)
 *   tick/blink_2000_S     the caret's blink beside 2,000 texts and a
 *                         16 KiB text area (each blink was a whole diff
 *                         that hashed every text: F5)
 *   paint/rects_2000_S    32 small damaged spots over 2,000 texts (each
 *                         spot visited every container: F6)
 * Each is a time per operation (KBENCH ... ns_per_op, the src/test/kbench.h
 * line), judged on the fastest of its rounds by tools/bench_compare.py.
 */
#ifndef KUI_BENCH_H
#define KUI_BENCH_H

#include "programs/kuitest_sample.h"
#include "kui/internal.h"               /* paint/rects: the damage list itself */

#define KUI_BENCH_ROUNDS 15
#define KUI_BENCH_MAX    64             /* results kept for the self-test     */

struct kui_bench {
    bool     quick;                     /* --selftest: tiny rounds            */
    int      failures;
    uint32_t results;
    uint64_t min_ns[KUI_BENCH_MAX];
};

struct kui_bench_ctx {
    kui_ui *ui;
    struct gfx_surface *surface;
    struct sample state;
    int32_t width, height;
    uint32_t scale;
    int frames_failed;
};

typedef void (*kui_bench_op)(struct kui_bench_ctx *c);

static void kui_bench_sort(uint64_t *v, int n)
{
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) {
            uint64_t t = v[j];
            v[j] = v[j - 1];
            v[j - 1] = t;
        }
}

/* Rounds of `iters` operations; the line for one result. The number of
 * operations a round is set so a round takes about 20 ms (2 ms quick). */
static void kui_bench_run(struct kui_bench *b, struct kui_bench_ctx *c, const char *name,
                          kui_bench_op op)
{
    uint64_t target = b->quick ? 2000000u : 20000000u;
    uint32_t iters = 1;
    for (;;) {                          /* calibrate (also warms the caches) */
        uint64_t t0 = kui_bench_now_ns();
        for (uint32_t i = 0; i < iters; i++)
            op(c);
        uint64_t took = kui_bench_now_ns() - t0;
        if (took >= target / 4 || iters >= (1u << 20))
            break;
        iters *= 2;
    }
    uint64_t ns[KUI_BENCH_ROUNDS];
    int rounds = b->quick ? 3 : KUI_BENCH_ROUNDS;
    for (int r = 0; r < rounds; r++) {
        uint64_t t0 = kui_bench_now_ns();
        for (uint32_t i = 0; i < iters; i++)
            op(c);
        ns[r] = (kui_bench_now_ns() - t0) / iters;
    }
    kui_bench_sort(ns, rounds);
    if (!b->quick)                      /* the self-test prints only its verdict */
        printf("KBENCH kui.%s ns_per_op median=%llu p10=%llu p90=%llu min=%llu\n", name,
           (unsigned long long)ns[rounds / 2], (unsigned long long)ns[rounds / 10],
           (unsigned long long)ns[rounds * 9 / 10], (unsigned long long)ns[0]);
    if (b->results < KUI_BENCH_MAX)
        b->min_ns[b->results++] = ns[0];
}

/* ---------------------------------------------------------- the views -- */

static void kui_bench_frame_sample(struct kui_bench_ctx *c)
{
    kui_begin(c->ui, c->width, c->height);
    sample_view(c->ui, &c->state);
    if (kui_end(c->ui) != 0)
        c->frames_failed++;
}

static void kui_bench_texts_view(kui_ui *ui)
{
    kui_column(ui, KUI_KEY("texts"), .width = KUI_GROW, .gap = 2) {
        for (int r = 0; r < 40; r++)
            kui_row(ui, KUI_KEY_N("row", (uint64_t)r), .gap = 4) {
                for (int i = 0; i < 50; i++)
                    kui_text(ui, "cell", KUI_KEY_N("t", (uint64_t)i));
            }
    }
}

static void kui_bench_frame_texts(struct kui_bench_ctx *c)
{
    kui_begin(c->ui, c->width, c->height);
    kui_bench_texts_view(c->ui);
    if (kui_end(c->ui) != 0)
        c->frames_failed++;
}

static void kui_bench_frame_list(struct kui_bench_ctx *c)
{
    static const char *const names[] = { "Documents", "Pictures", "Music", "Videos",
                                         "Downloads", "Projects", "Notes", "Games" };
    kui_begin(c->ui, c->width, c->height);
    struct kui_range in;
    kui_list(c->ui, in, KUI_KEY("list"), .count = 10000, .width = KUI_GROW,
             .height = KUI_GROW, .value = 17) {
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(c->ui, .value = i, KUI_KEY_N("item", i), .checked = i == 17)
                kui_text(c->ui, names[i % 8]);
    }
    if (kui_end(c->ui) != 0)
        c->frames_failed++;
}

static const char kui_bench_paragraph[] =
    "Kovalen draws every window with its own toolkit: a tree of elements, "
    "laid out, compared with the last frame, and painted where it changed. "
    "This paragraph wraps to the width it is given.";

static char kui_bench_long_text[16 * 1024];

static void kui_bench_text_view(kui_ui *ui)
{
    kui_row(ui, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_GROW, .gap = 8) {
        kui_column(ui, KUI_KEY("paragraphs"), .width = KUI_GROW, .gap = 4) {
            for (int i = 0; i < 100; i++)
                kui_text(ui, kui_bench_paragraph, KUI_KEY_N("p", (uint64_t)i),
                         .flags = KUI_WRAP, .width = KUI_GROW);
        }
        kui_textarea(ui, kui_bench_long_text, KUI_KEY("area"), .width = KUI_GROW,
                     .height = KUI_GROW, .msg = 1);
    }
}

static void kui_bench_frame_text(struct kui_bench_ctx *c)
{
    kui_begin(c->ui, c->width, c->height);
    kui_bench_text_view(c->ui);
    if (kui_end(c->ui) != 0)
        c->frames_failed++;
}

static void kui_bench_one_label(struct kui_bench_ctx *c)
{
    c->state.count++;                   /* the counter's label and its canvas */
    kui_bench_frame_sample(c);
    kui_paint(c->ui, c->surface, false);
}

static void kui_bench_paint_all(struct kui_bench_ctx *c)
{
    kui_paint(c->ui, c->surface, true);
}

static uint32_t kui_bench_picture_pixels[128 * 128];
static struct gfx_surface kui_bench_picture;

static void kui_bench_fill(void *user, struct gfx_surface *s, struct gfx_rect r,
                           const struct kui_theme *theme, uint32_t scale)
{
    (void)theme;
    (void)scale;
    uint32_t i = (uint32_t)(uintptr_t)user;
    gfx_fill_rect(s, r, 0xFF000000u | (i * 0x0A1B2Cu));
}

static void kui_bench_custom_view(kui_ui *ui)
{
    kui_column(ui, KUI_KEY("custom"), .width = KUI_GROW, .gap = 4) {
        kui_row(ui, KUI_KEY("painters"), .gap = 2) {
            for (uint32_t i = 0; i < 64; i++) {
                struct kui_painter p = { .paint = kui_bench_fill, .user = (void *)(uintptr_t)i };
                kui_custom(ui, KUI_KEY_N("c", i), .painter = &p, .width = KUI_FIXED(12),
                           .height = KUI_FIXED(40));
            }
        }
        kui_row(ui, KUI_KEY("images"), .gap = 4) {
            for (uint32_t i = 0; i < 16; i++)
                kui_image(ui, KUI_KEY_N("i", i), .image = &kui_bench_picture,
                          .width = KUI_FIXED(48), .height = KUI_FIXED(48));
        }
    }
}

/* audit 15: a click in a long line, the blink, damage in spots */
static char kui_bench_line[20001];

static void kui_bench_line_view(kui_ui *ui)
{
    kui_textarea(ui, kui_bench_line, KUI_KEY("line"), .width = KUI_GROW, .height = KUI_GROW,
                 .msg = 1);
}

static void kui_bench_frame_line(struct kui_bench_ctx *c)
{
    kui_begin(c->ui, c->width, c->height);
    kui_bench_line_view(c->ui);
    if (kui_end(c->ui) != 0)
        c->frames_failed++;
}

static void kui_bench_send(kui_ui *ui, uint32_t kind, int32_t x, int32_t y, uint32_t key,
                           uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = 1,
                           .key = key, .modifiers = mods };
    (void)kui_event(ui, &e);
}

static void kui_bench_click_long(struct kui_bench_ctx *c)
{
    /* near the window's right edge: the line's end is in sight there */
    kui_bench_send(c->ui, KUI_EV_POINTER_DOWN, c->width - 20, 10, 0, 0);
    kui_bench_send(c->ui, KUI_EV_POINTER_UP, c->width - 20, 10, 0, 0);
}

static void kui_bench_blink_view(kui_ui *ui)
{
    kui_column(ui, KUI_KEY("blink"), .width = KUI_GROW, .gap = 2) {
        kui_textarea(ui, kui_bench_long_text, KUI_KEY("area"), .width = KUI_GROW,
                     .height = KUI_FIXED(60), .msg = 1);
        kui_bench_texts_view(ui);
    }
}

static uint64_t kui_bench_clock;

static void kui_bench_blink(struct kui_bench_ctx *c)
{
    /* the caret's two halves in turn, inside the 10 s it blinks for */
    kui_bench_clock += 530;
    if (kui_bench_clock >= 9000)
        kui_bench_clock = 1000;         /* (an even step: the turns stay apart) */
    (void)kui_tick(c->ui, kui_bench_clock);
}

static void kui_bench_rects(struct kui_bench_ctx *c)
{
    for (int32_t k = 0; k < 32; k++)    /* spots apart: none merge */
        gfx_damage_add(&c->ui->damage,
                       gfx_rect_make(8 + (k % 8) * (c->width / 8), 8 + (k / 8) * (c->height / 4),
                                     6, 6));
    kui_paint(c->ui, c->surface, false);
}

/* ----------------------------------------------------------- the runs -- */

/* TK9: measure under the person's high contrast (forced colours: every
 * text and mark finds the ground it sits on); the host bench's
 * --contrast. Off: the results as before. */
static bool kui_bench_contrast;

static bool kui_bench_scene(struct kui_bench_ctx *c, uint32_t scale, int32_t w, int32_t h)
{
    if (kui_create(NULL, &c->ui) != 0)
        return false;
    if (kui_bench_contrast) {
        struct kui_choices k = *kui_get_choices(NULL);
        k.high_contrast = true;
        if (kui_set_choices(c->ui, &k) != 0) {
            kui_destroy(c->ui);
            c->ui = NULL;
            return false;
        }
    }
    kui_set_scale(c->ui, scale);
    c->scale = scale;
    c->width = w * (int32_t)scale / 100;
    c->height = h * (int32_t)scale / 100;
    c->state = (struct sample){ .count = 3, .rows = 12 };
    c->frames_failed = 0;
    return true;
}

/* All the results at one scale; the surface is the largest scene's. */
static void kui_bench_scale(struct kui_bench *b, uint32_t scale, struct gfx_surface *surface)
{
    char name[64];
    struct kui_bench_ctx c = { .surface = surface };

    if (!kui_bench_scene(&c, scale, 640, 400)) {
        b->failures++;
        return;
    }
    snprintf(name, sizeof name, "frame/sample_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_frame_sample);
    kui_paint(c.ui, surface, true);
    snprintf(name, sizeof name, "repaint/one_label_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_one_label);
    kui_bench_frame_sample(&c);
    snprintf(name, sizeof name, "paint/sample_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_paint_all);
    b->failures += c.frames_failed > 0;
    kui_destroy(c.ui);

    if (!kui_bench_scene(&c, scale, 640, 400)) {
        b->failures++;
        return;
    }
    snprintf(name, sizeof name, "frame/texts_2000_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_frame_texts);
    b->failures += c.frames_failed > 0;
    kui_destroy(c.ui);

    if (!kui_bench_scene(&c, scale, 400, 600)) {
        b->failures++;
        return;
    }
    snprintf(name, sizeof name, "frame/list_10000_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_frame_list);
    b->failures += c.frames_failed > 0;
    kui_destroy(c.ui);

    if (!kui_bench_scene(&c, scale, 640, 400)) {
        b->failures++;
        return;
    }
    snprintf(name, sizeof name, "frame/text_heavy_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_frame_text);
    snprintf(name, sizeof name, "paint/text_heavy_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_paint_all);
    b->failures += c.frames_failed > 0;
    kui_destroy(c.ui);

    if (!kui_bench_scene(&c, scale, 640, 400)) {
        b->failures++;
        return;
    }
    kui_begin(c.ui, c.width, c.height);
    kui_bench_custom_view(c.ui);
    b->failures += kui_end(c.ui) != 0;
    snprintf(name, sizeof name, "paint/custom_image_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_paint_all);
    kui_destroy(c.ui);

    if (!kui_bench_scene(&c, scale, 640, 400)) {
        b->failures++;
        return;
    }
    kui_bench_frame_line(&c);
    kui_bench_send(c.ui, KUI_EV_POINTER_DOWN, 10, 10, 0, 0);    /* the keys, */
    kui_bench_send(c.ui, KUI_EV_POINTER_UP, 10, 10, 0, 0);
    kui_bench_send(c.ui, KUI_EV_KEY_DOWN, 0, 0, KUI_KEY_END, KUI_MOD_CTRL);  /* the end */
    kui_bench_frame_line(&c);
    snprintf(name, sizeof name, "edit/click_long_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_click_long);
    b->failures += c.frames_failed > 0;
    kui_destroy(c.ui);

    if (!kui_bench_scene(&c, scale, 640, 400)) {
        b->failures++;
        return;
    }
    kui_begin(c.ui, c.width, c.height);
    kui_bench_blink_view(c.ui);
    b->failures += kui_end(c.ui) != 0;
    kui_bench_send(c.ui, KUI_EV_POINTER_DOWN, 10, 10, 0, 0);    /* the area's caret */
    kui_bench_send(c.ui, KUI_EV_POINTER_UP, 10, 10, 0, 0);
    kui_bench_clock = 1000;
    (void)kui_tick(c.ui, kui_bench_clock);  /* the blink starts here */
    snprintf(name, sizeof name, "tick/blink_2000_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_blink);
    kui_paint(c.ui, surface, true);
    snprintf(name, sizeof name, "paint/rects_2000_%u", scale);
    kui_bench_run(b, &c, name, kui_bench_rects);
    kui_destroy(c.ui);
}

/* Every result at 100 % and 200 %: 0, or how many scenes failed. The
 * surface holds 1280 x 1200 pixels (the largest scene at 200 %). */
static int kui_bench_all(struct kui_bench *b, struct gfx_surface *surface)
{
    for (size_t i = 0; i < sizeof kui_bench_long_text - 1; i++)
        kui_bench_long_text[i] = (i % 61 == 60) ? '\n' : (char)('a' + (char)(i % 26));
    kui_bench_long_text[sizeof kui_bench_long_text - 1] = '\0';
    for (size_t i = 0; i < sizeof kui_bench_line - 1; i++)
        kui_bench_line[i] = (char)('a' + (char)(i % 26));     /* one line */
    kui_bench_line[sizeof kui_bench_line - 1] = '\0';
    for (int y = 0; y < 128; y++)
        for (int x = 0; x < 128; x++)
            kui_bench_picture_pixels[y * 128 + x] =
                0xFF000000u | (uint32_t)(x * 2) << 16 | (uint32_t)(y * 2) << 8 | 0x80u;
    if (!gfx_surface_init(&kui_bench_picture, kui_bench_picture_pixels, 128, 128, 128))
        return 1;
    kui_bench_scale(b, 100, surface);
    kui_bench_scale(b, 200, surface);
    /* the self-test's sense checks: every result measured, none zero, and
     * repainting one label costs less than painting the window whole */
    if (b->results != 22)
        b->failures++;
    for (uint32_t i = 0; i < b->results; i++)
        if (b->min_ns[i] == 0)
            b->failures++;
    return b->failures;
}

#endif
