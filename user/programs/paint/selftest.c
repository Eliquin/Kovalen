/*
 * selftest.c - `paint --selftest`: checks the picture core on its own.
 *
 * The core (image.c, history.c, raster.c, select.c, colors.c, fileio.c)
 * and the coordinate maps of view.c draw no user interface, so they can
 * be tested without a screen: the kernel's test suite runs this
 * (src/proc/paint_test.c) and only looks at the exit code. 0 means every
 * check passed; otherwise the first failing check of each test is
 * printed with its line number, and the exit code is 1.
 *
 * What is covered:
 *   - limits: sizes Paint refuses, a BMP too large refused BEFORE any
 *     memory is taken for it, a PNG file named as such;
 *   - colours: RGB -> HSV -> RGB for many colours, "#RRGGBB" and "#RGB";
 *   - rasterization: lines include both ends and have no gaps, rectangle
 *     and ellipse outlines touch their box and stay inside it, polygons
 *     sampled at pixel centres;
 *   - the flood fill against a simple (slow) reference fill on random
 *     pictures, also with a stack of 1, 2 and 4 runs so the "rescan
 *     later" path runs, and on a maze that defeats small stacks;
 *   - undo/redo of strokes, of live previews (put back and redrawn), of
 *     crop and resize; the saved state; the step limit;
 *   - moving a selection (the hole gets colour 2) and its undo;
 *   - the zoom maps: round trips at every zoom and the slider's scale,
 *     and the zoomed rendering against the maps;
 *   - BMP save -> load round trips (24 and 32 bits), the safe save
 *     failing at each step with the old file intact and nothing left;
 *   - out of memory at every allocation of the operations: always an
 *     error and an unchanged picture, never a crash;
 *   - speed: rendering a 2000 x 1500 picture's visible part, filling it,
 *     and an undo of the fill (`paint --selftest big`: 4000 x 3000);
 *   - THE WINDOW, headless (main.c's scenes), driven as a person and an
 *     agent drive it: drawing with the pointer and undoing it, the tools,
 *     colours and zoom by clicks and keys, the menus by keys, the
 *     dialogs' errors (numbers that aren't, sizes too big, a skew out of
 *     range), the unsaved-changes question, the file chooser played by
 *     the test (refused, failed, a hostile file, a .png name, a good
 *     save), Paste from, a dropped picture, full screen, and what agents
 *     may and may not do (refusals: -EACCES; allowed: undoable, and said);
 *   - the golden pictures of the window, dark and light (golden.h).
 */
#include "paint.h"
#include "golden.h"

#define TEST_DIR "/tmp/paint-selftest"

static unsigned checks;

#define CHECK(condition)                                                        \
    do {                                                                        \
        checks++;                                                               \
        if (!(condition)) {                                                     \
            printf("paint selftest: FAILED at selftest.c:%d: %s\n", __LINE__,     \
                   #condition);                                                 \
            return false;                                                       \
        }                                                                       \
    } while (0)

/* ------------------------------------------------------------- helpers -- */

static uint32_t seed = 12345;

static uint32_t next_random(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static int32_t random_in(int32_t n)
{
    return (int32_t)(next_random() % (uint32_t)n);
}

#define WHITE gfx_rgb(0xFF, 0xFF, 0xFF)
#define BLACK gfx_rgb(0, 0, 0)
#define RED   gfx_rgb(0xFF, 0, 0)
#define BLUE  gfx_rgb(0, 0, 0xFF)

static uint32_t pixel(const struct gfx_surface *s, int32_t x, int32_t y)
{
    return s->pixels[(size_t)y * s->stride + x];
}

static void set_pixel(struct gfx_surface *s, int32_t x, int32_t y, uint32_t c)
{
    s->pixels[(size_t)y * s->stride + x] = c;
}

static bool same(const struct gfx_surface *a, const struct gfx_surface *b)
{
    if (a->width != b->width || a->height != b->height)
        return false;
    for (int32_t y = 0; y < a->height; y++)
        if (memcmp(a->pixels + (size_t)y * a->stride, b->pixels + (size_t)y * b->stride,
                   (size_t)a->width * 4) != 0)
            return false;
    return true;
}

static int64_t count_color(const struct gfx_surface *s, uint32_t c)
{
    int64_t n = 0;
    for (int32_t y = 0; y < s->height; y++)
        for (int32_t x = 0; x < s->width; x++)
            n += pixel(s, x, y) == c;
    return n;
}

static void random_picture(struct gfx_surface *s)
{
    for (int32_t y = 0; y < s->height; y++)
        for (int32_t x = 0; x < s->width; x++)
            set_pixel(s, x, y, gfx_rgb(next_random() & 0xFF, next_random() & 0xFF, next_random() & 0xFF));
}

static bool copy_of(const struct gfx_surface *s, struct gfx_surface *out)
{
    return image_copy_rect(s, gfx_surface_rect(s), out) == 0;
}

/* --------------------------------------------------------------- limits -- */

static bool test_limits(void)
{
    CHECK(image_size_ok(1, 1) == 0);
    CHECK(image_size_ok(PAINT_MAX_SIDE, 4096) == 0);
    CHECK(image_size_ok(0, 10) == -EINVAL);
    CHECK(image_size_ok(10, -1) == -EINVAL);
    CHECK(image_size_ok(PAINT_MAX_SIDE + 1, 1) == -EFBIG);
    CHECK(image_size_ok(8000, 8000) == -EFBIG);          /* 64 million pixels */
    CHECK(image_size_ok(INT32_MAX, INT32_MAX) == -EFBIG);
    struct gfx_surface s;
    CHECK(image_new(&s, 9000, 10, WHITE) == -EFBIG);
    CHECK(image_new(&s, 0, 10, WHITE) == -EINVAL);

    /* A BMP header claiming 9000 x 9000: refused from the header alone. */
    uint8_t bmp[54 + 16];
    memset(bmp, 0, sizeof bmp);
    bmp[0] = 'B';
    bmp[1] = 'M';
    *(uint32_t *)(bmp + 2) = sizeof bmp;
    *(uint32_t *)(bmp + 10) = 54;
    *(uint32_t *)(bmp + 14) = 40;
    *(int32_t *)(bmp + 18) = 9000;
    *(int32_t *)(bmp + 22) = 9000;
    *(uint16_t *)(bmp + 26) = 1;
    *(uint16_t *)(bmp + 28) = 24;
    int h = file_open(TEST_DIR "/huge.bmp", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    CHECK(file_write(h, bmp, sizeof bmp) == (long)sizeof bmp);
    handle_close(h);
    char detail[300];
    int bits;
    uint64_t size;
    memset(&s, 0, sizeof s);
    CHECK(picture_load(TEST_DIR "/huge.bmp", &s, &bits, &size, detail, sizeof detail) == -EFBIG);
    CHECK(s.pixels == NULL);
    CHECK(strstr(detail, "too large") != NULL);

    /* A PNG is named as one, not called broken. */
    static const uint8_t png[16] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    h = file_open(TEST_DIR "/a.png", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    CHECK(file_write(h, png, sizeof png) == (long)sizeof png);
    handle_close(h);
    CHECK(picture_load(TEST_DIR "/a.png", &s, &bits, &size, detail, sizeof detail) < 0);
    CHECK(strstr(detail, "PNG") != NULL);
    CHECK(picture_load(TEST_DIR "/missing.bmp", &s, &bits, &size, detail, sizeof detail) ==
          -ENOENT);
    CHECK(picture_load(TEST_DIR, &s, &bits, &size, detail, sizeof detail) == -EISDIR);
    file_delete(TEST_DIR "/huge.bmp");
    file_delete(TEST_DIR "/a.png");
    return true;
}

/* -------------------------------------------------------------- colours -- */

static bool test_colors(void)
{
    for (int i = 0; i < 3000; i++) {
        uint32_t c = i < PALETTE_COUNT ? palette[i]
                                       : gfx_rgb(next_random() & 0xFF, next_random() & 0xFF, next_random() & 0xFF);
        c |= 0xFF000000u;
        CHECK(color_from_hsv(color_to_hsv(c)) == c);
        char hex[8];
        color_to_hex(c, hex);
        uint32_t back;
        CHECK(strlen(hex) == 7 && hex[0] == '#');
        CHECK(color_from_hex(hex, &back) && back == c);
    }
    struct hsv red = color_to_hsv(RED);
    CHECK(red.h < 0.01f && red.s > 0.99f && red.v > 0.99f);
    struct hsv blue = color_to_hsv(BLUE);
    CHECK(blue.h > 239.9f && blue.h < 240.1f);
    CHECK(color_from_hsv((struct hsv){ 120.0f, 1.0f, 1.0f }) == gfx_rgb(0, 0xFF, 0));
    CHECK(color_from_hsv((struct hsv){ 360.0f, 1.0f, 1.0f }) == RED);   /* wraps */
    CHECK(color_from_hsv((struct hsv){ 0.0f, 0.0f, 0.5f }) == gfx_rgb(128, 128, 128));
    uint32_t c;
    CHECK(color_from_hex("#abc", &c) && c == gfx_rgb(0xAA, 0xBB, 0xCC));
    CHECK(color_from_hex("1A2b3C", &c) && c == gfx_rgb(0x1A, 0x2B, 0x3C));
    CHECK(!color_from_hex("#ab", &c));
    CHECK(!color_from_hex("#gg0000", &c));
    CHECK(!color_from_hex("", &c));
    CHECK(!color_from_hex("#1234567", &c));
    return true;
}

/* -------------------------------------------------------- rasterization -- */

struct points {
    int32_t x[2048], y[2048];
    int     n;
};

static void collect(void *context, int32_t x, int32_t y)
{
    struct points *p = context;
    if (p->n < 2048) {
        p->x[p->n] = x;
        p->y[p->n] = y;
    }
    p->n++;
}

static int32_t iabs(int32_t v)
{
    return v < 0 ? -v : v;
}

static bool test_raster(void)
{
    static struct points p;
    for (int i = 0; i < 2000; i++) {
        int32_t x0 = random_in(400) - 200, y0 = random_in(400) - 200;
        int32_t x1 = random_in(400) - 200, y1 = random_in(400) - 200;
        if (i == 0)
            x1 = x0, y1 = y0;                       /* a single point */
        p.n = 0;
        int32_t n = raster_line_points(x0, y0, x1, y1, collect, &p);
        int32_t dx = iabs(x1 - x0), dy = iabs(y1 - y0);
        CHECK(n == p.n);
        CHECK(n == (dx > dy ? dx : dy) + 1);
        CHECK(p.x[0] == x0 && p.y[0] == y0);
        CHECK(p.x[n - 1] == x1 && p.y[n - 1] == y1);
        for (int k = 1; k < n; k++)
            CHECK(iabs(p.x[k] - p.x[k - 1]) <= 1 && iabs(p.y[k] - p.y[k - 1]) <= 1);
    }

    struct gfx_surface s;
    CHECK(image_new(&s, 64, 48, WHITE) == 0);
    struct target t;
    target_init(&t, &s, NULL);
    t.color = BLACK;
    /* A 1-pixel pencil line: exactly its points, both ends. */
    raster_line(&t, TIP_SQUARE, 1, 3, 5, 40, 30);
    CHECK(pixel(&s, 3, 5) == BLACK && pixel(&s, 40, 30) == BLACK);
    CHECK(count_color(&s, BLACK) == 38);
    /* Lines leaving the picture are cut, not wrapped or crashing. */
    raster_line(&t, TIP_ROUND, 9, -100, -100, 1000, 1000);
    raster_line(&t, TIP_SLASH, 7, 70, -5, -9, 60);

    /* A rectangle outline: corners in, one pixel out stays white. */
    gfx_clear(&s, WHITE);
    struct gfx_rect r = gfx_rect_make(10, 8, 20, 15);
    raster_rect_outline(&t, r, 1);
    CHECK(pixel(&s, 10, 8) == BLACK && pixel(&s, 29, 22) == BLACK);
    CHECK(pixel(&s, 9, 8) == WHITE && pixel(&s, 30, 22) == WHITE && pixel(&s, 11, 9) == WHITE);
    CHECK(count_color(&s, BLACK) == 2 * 20 + 2 * 13);

    /* An ellipse fills up to every side of its box, never beyond. */
    for (int k = 0; k < 40; k++) {
        gfx_clear(&s, WHITE);
        r = gfx_rect_make(random_in(20), random_in(15), 1 + random_in(40), 1 + random_in(30));
        if (k & 1)
            raster_ellipse_fill(&t, r);
        else
            raster_ellipse_outline(&t, r, 1 + random_in(4));
        bool top = false, bottom = false, left = false, right = false;
        for (int32_t y = 0; y < s.height; y++)
            for (int32_t x = 0; x < s.width; x++) {
                if (pixel(&s, x, y) != BLACK)
                    continue;
                CHECK(gfx_rect_contains(r, x, y));
                top |= y == r.y;
                bottom |= y == r.y + r.h - 1;
                left |= x == r.x;
                right |= x == r.x + r.w - 1;
            }
        CHECK(top && bottom && left && right);
    }

    /* A square polygon sampled at pixel centres: exactly its pixels. */
    gfx_clear(&s, WHITE);
    struct fpoint sq[4] = { { 5, 5 }, { 15, 5 }, { 15, 12 }, { 5, 12 } };
    raster_polygon_fill(&t, sq, 4);
    CHECK(count_color(&s, BLACK) == 10 * 7);
    CHECK(pixel(&s, 5, 5) == BLACK && pixel(&s, 14, 11) == BLACK && pixel(&s, 15, 11) == WHITE);

    /* Every box shape stays inside its box. */
    for (int k = SHAPE_TRIANGLE; k < SHAPE_COUNT; k++) {
        struct fpoint out[16];
        int n = shape_outline((enum shape_kind)k, 4, 6, 50, 40, out);
        CHECK(n >= 3 && n <= 12);
        for (int i = 0; i < n; i++)
            CHECK(out[i].x >= 4 && out[i].x <= 50 && out[i].y >= 6 && out[i].y <= 40);
    }
    gfx_surface_free(&s);
    return true;
}

/* ----------------------------------------------------------- flood fill -- */

/* The reference: a plain breadth-first fill with a queue of every pixel. */
static int64_t reference_fill(struct gfx_surface *s, int32_t x, int32_t y, uint32_t color)
{
    static int32_t queue[128 * 96];
    uint32_t from = pixel(s, x, y);
    if (from == color)
        return 0;
    size_t head = 0, tail = 0;
    set_pixel(s, x, y, color);
    queue[tail++] = y * s->width + x;
    int64_t n = 0;
    while (head < tail) {
        int32_t at = queue[head++], px = at % s->width, py = at / s->width;
        n++;
        const int32_t dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
        for (int d = 0; d < 4; d++) {
            int32_t nx = px + dx[d], ny = py + dy[d];
            if (nx < 0 || ny < 0 || nx >= s->width || ny >= s->height ||
                pixel(s, nx, ny) != from)
                continue;
            set_pixel(s, nx, ny, color);
            queue[tail++] = ny * s->width + nx;
        }
    }
    return n;
}

static bool test_flood_fill(void)
{
    struct gfx_surface a, b;
    CHECK(image_new(&a, 128, 96, WHITE) == 0);
    CHECK(image_new(&b, 128, 96, WHITE) == 0);
    struct target t;
    static const size_t stacks[] = { 1, 2, 4, 16384 };
    for (int round = 0; round < 120; round++) {
        /* Random walls; more of them, the more broken the area. */
        int density = 30 + round % 4 * 8;
        for (int32_t y = 0; y < a.height; y++)
            for (int32_t x = 0; x < a.width; x++)
                set_pixel(&a, x, y, random_in(100) < density ? BLACK : WHITE);
        gfx_blit(&b, 0, 0, &a, gfx_surface_rect(&a));
        int32_t x = random_in(a.width), y = random_in(a.height);
        flood_stack_limit = stacks[round % 4];
        target_init(&t, &a, NULL);
        t.color = RED;
        int64_t got = raster_flood_fill(&t, x, y);
        int64_t want = reference_fill(&b, x, y, RED);
        CHECK(got == want);
        CHECK(same(&a, &b));
    }

    /* A serpentine maze: one long path, rows alternately open on the
     * left and right - the worst case for a scanline fill's stack. */
    gfx_clear(&a, WHITE);
    for (int32_t y = 1; y < a.height; y += 2)
        for (int32_t x = 0; x < a.width; x++)
            if ((y / 2) % 2 == 0 ? x != a.width - 1 : x != 0)
                set_pixel(&a, x, y, BLACK);
    for (int k = 0; k < 4; k++) {
        gfx_blit(&b, 0, 0, &a, gfx_surface_rect(&a));
        struct gfx_surface c;
        CHECK(copy_of(&a, &c));
        flood_stack_limit = stacks[k];
        target_init(&t, &c, NULL);
        t.color = BLUE;
        CHECK(raster_flood_fill(&t, 0, 0) == reference_fill(&b, 0, 0, BLUE));
        CHECK(same(&b, &c));
        gfx_surface_free(&c);
    }
    flood_stack_limit = 16384;

    /* Filling with the colour that is there: nothing. Outside: nothing. */
    target_init(&t, &a, NULL);
    t.color = WHITE;
    CHECK(raster_flood_fill(&t, 0, 0) == 0);
    CHECK(raster_flood_fill(&t, -1, 5) == 0);
    CHECK(raster_flood_fill(&t, 5, a.height) == 0);
    gfx_surface_free(&a);
    gfx_surface_free(&b);
    return true;
}

/* ------------------------------------------------------------ undo/redo -- */

static bool test_history(void)
{
    struct history h;
    history_init(&h);
    struct gfx_surface img, original, stroked;
    CHECK(image_new(&img, 300, 200, WHITE) == 0);
    random_picture(&img);
    CHECK(copy_of(&img, &original));
    CHECK(!history_modified(&h) && !history_can_undo(&h) && !history_can_redo(&h));

    /* A stroke. */
    struct target t;
    CHECK(history_begin(&h, &img, "Pencil", false) == 0);
    target_init(&t, &img, &h);
    t.color = BLACK;
    raster_line(&t, TIP_ROUND, 5, 10, 10, 120, 15);
    history_commit(&h);
    CHECK(t.error == 0);
    CHECK(!same(&img, &original));
    CHECK(h.bytes < (size_t)img.width * img.height * 4 / 2);   /* tiles, not a copy */
    CHECK(copy_of(&img, &stroked));
    CHECK(history_modified(&h) && history_can_undo(&h));
    CHECK(strcmp(history_undo_name(&h), "Pencil") == 0);
    CHECK(history_undo(&h, &img) == 0 && same(&img, &original));
    CHECK(history_can_redo(&h) && strcmp(history_redo_name(&h), "Pencil") == 0);
    CHECK(history_redo(&h, &img) == 0 && same(&img, &stroked));
    CHECK(history_undo(&h, &img) == 0 && same(&img, &original));
    CHECK(history_undo(&h, &img) == 1);                    /* nothing more */
    CHECK(history_redo(&h, &img) == 0 && same(&img, &stroked));
    CHECK(history_redo(&h, &img) == 1);

    /* The saved state follows undo and redo. */
    history_mark_saved(&h);
    CHECK(!history_modified(&h));
    history_undo(&h, &img);
    CHECK(history_modified(&h));
    history_redo(&h, &img);
    CHECK(!history_modified(&h));

    /* Save as through the chooser (TK5d): the saved state is the one
     * written, not the one when the portal's answer comes. */
    history_mark_written(&h);
    CHECK(history_begin(&h, &img, "Dot", false) == 0);
    target_init(&t, &img, &h);
    t.color = pixel(&img, 1, 1) ^ 0xFFFFFF;          /* a real change */
    raster_pixel(&t, 1, 1);
    history_commit(&h);
    history_mark_saved_written(&h);
    CHECK(history_modified(&h));                    /* drawn meanwhile */
    history_undo(&h, &img);
    CHECK(!history_modified(&h) && same(&img, &stroked));
    /* The written state dropped (undo, then a new step): never clean. */
    history_redo(&h, &img);
    history_mark_written(&h);
    history_undo(&h, &img);
    CHECK(history_begin(&h, &img, "Dot", false) == 0);
    target_init(&t, &img, &h);
    t.color = pixel(&img, 2, 2) ^ 0xFFFFFF;          /* a real change */
    raster_pixel(&t, 2, 2);
    history_commit(&h);
    history_mark_saved_written(&h);
    CHECK(history_modified(&h));
    history_undo(&h, &img);
    CHECK(history_modified(&h));
    CHECK(same(&img, &stroked));
    history_mark_saved(&h);
    CHECK(!history_modified(&h));

    /* A live preview: drawn, put back, drawn elsewhere, then kept. */
    struct gfx_surface before_live;
    CHECK(copy_of(&img, &before_live));
    CHECK(history_begin(&h, &img, "Rectangle", true) == 0);
    target_init(&t, &img, &h);
    t.color = RED;
    raster_fill_rect(&t, gfx_rect_make(100, 100, 80, 50));
    history_restore_drawn(&h, &img);
    CHECK(same(&img, &before_live));
    raster_fill_rect(&t, gfx_rect_make(150, 20, 70, 90));
    history_restore_drawn(&h, &img);
    raster_fill_rect(&t, gfx_rect_make(5, 120, 30, 30));
    history_commit(&h);
    CHECK(count_color(&img, RED) >= 900);
    CHECK(pixel(&img, 160, 30) != RED || pixel(&before_live, 160, 30) == RED);
    CHECK(history_undo(&h, &img) == 0 && same(&img, &before_live));
    CHECK(history_redo(&h, &img) == 0 && pixel(&img, 10, 125) == RED);
    /* ...and a cancelled one leaves nothing. */
    struct gfx_surface before_cancel;
    CHECK(copy_of(&img, &before_cancel));
    CHECK(history_begin(&h, &img, "Ellipse", true) == 0);
    raster_ellipse_fill(&t, gfx_rect_make(0, 0, 300, 200));
    history_cancel(&h, &img);
    CHECK(same(&img, &before_cancel));
    CHECK(strcmp(history_undo_name(&h), "Rectangle") == 0);

    /* Crop: the picture changes size; undo brings the old one back. */
    struct gfx_surface cropped, before_crop;
    CHECK(copy_of(&img, &before_crop));
    CHECK(image_copy_rect(&img, gfx_rect_make(50, 40, 100, 60), &cropped) == 0);
    CHECK(pixel(&cropped, 0, 0) == pixel(&img, 50, 40));
    history_replace_picture(&h, &img, &cropped, "Crop");
    CHECK(img.width == 100 && img.height == 60);
    CHECK(history_undo(&h, &img) == 0 && same(&img, &before_crop));
    CHECK(history_redo(&h, &img) == 0 && img.width == 100 && img.height == 60);
    CHECK(pixel(&img, 99, 59) == pixel(&before_crop, 149, 99));

    /* Resize to twice the size: whole-factor enlarging is sharp. */
    struct gfx_surface small, big;
    CHECK(copy_of(&img, &small));
    CHECK(image_resized(&img, 200, 120, &big) == 0);
    history_replace_picture(&h, &img, &big, "Resize");
    CHECK(img.width == 200 && img.height == 120);
    for (int k = 0; k < 200; k++) {
        int32_t x = random_in(100), y = random_in(60);
        CHECK(pixel(&img, 2 * x + 1, 2 * y + 1) == pixel(&small, x, y));
    }
    /* A stroke on the resized picture, then undo all the way. */
    CHECK(history_begin(&h, &img, "Brush", false) == 0);
    target_init(&t, &img, &h);
    t.color = BLUE;
    raster_line(&t, TIP_ROUND, 3, 0, 0, 199, 119);
    history_commit(&h);
    CHECK(history_undo(&h, &img) == 0 && history_undo(&h, &img) == 0);
    CHECK(same(&img, &small));
    CHECK(history_undo(&h, &img) == 0 && same(&img, &before_crop));
    CHECK(history_redo(&h, &img) == 0 && history_redo(&h, &img) == 0 &&
          history_redo(&h, &img) == 0);
    CHECK(img.width == 200 && pixel(&img, 0, 0) == BLUE);

    /* A new step drops the redo steps. */
    CHECK(history_undo(&h, &img) == 0 && history_can_redo(&h));
    CHECK(history_begin(&h, &img, "Pencil", false) == 0);
    target_init(&t, &img, &h);
    raster_pixel(&t, 3, 3);
    history_commit(&h);
    CHECK(!history_can_redo(&h));

    /* At most HISTORY_MAX_STEPS steps: the oldest go. */
    history_clear(&h);
    for (int i = 0; i < HISTORY_MAX_STEPS + 20; i++) {
        CHECK(history_begin(&h, &img, "Pencil", false) == 0);
        target_init(&t, &img, &h);
        t.color = gfx_rgb((uint32_t)i, 0, 0);
        raster_pixel(&t, i, 0);
        history_commit(&h);
    }
    int undone = 0;
    while (history_undo(&h, &img) == 0)
        undone++;
    CHECK(undone == HISTORY_MAX_STEPS);
    CHECK(pixel(&img, 19, 0) == gfx_rgb(19, 0, 0) && pixel(&img, 20, 0) != gfx_rgb(20, 0, 0));
    CHECK(history_modified(&h));        /* the saved state was dropped */

    /* A step that changes nothing is not kept. */
    history_clear(&h);
    CHECK(history_begin(&h, &img, "Nothing", false) == 0);
    history_commit(&h);
    CHECK(!history_can_undo(&h));

    history_free(&h);
    gfx_surface_free(&img);
    gfx_surface_free(&original);
    gfx_surface_free(&stroked);
    gfx_surface_free(&before_live);
    gfx_surface_free(&before_cancel);
    gfx_surface_free(&before_crop);
    gfx_surface_free(&small);
    return true;
}

/* ------------------------------------------------------------ selection -- */

/* A floating selection drawn (M4's faster drawing) against the plain
 * rule, pixel by pixel: every move of a preview restores, fills the hole
 * and draws the pixels stretched to rect (nearest pixel), masked and
 * see-through as set; random sizes, places (partly off the picture),
 * stretches, masks, holes, over several moves of one live step. */
static bool test_selection_draw_exact(void)
{
    for (int round = 0; round < 60; round++) {
        struct gfx_surface img, original, want;
        CHECK(image_new(&img, 70, 50, WHITE) == 0);
        random_picture(&img);
        CHECK(copy_of(&img, &original));
        CHECK(copy_of(&img, &want));
        struct history h;
        history_init(&h);
        CHECK(history_begin(&h, &img, "Move", true) == 0);
        struct selection sel;
        memset(&sel, 0, sizeof sel);
        int32_t pw = 1 + random_in(30), ph = 1 + random_in(20);
        CHECK(image_new(&sel.pixels, pw, ph, WHITE) == 0);
        random_picture(&sel.pixels);
        for (int32_t i = 0; i < pw * ph / 3; i++)       /* some of the key colour */
            sel.pixels.pixels[random_in(ph) * sel.pixels.stride + random_in(pw)] = RED;
        bool masked = random_in(2) != 0;
        if (masked) {
            sel.mask = malloc((size_t)pw * ph);
            CHECK(sel.mask != NULL);
            for (int32_t i = 0; i < pw * ph; i++)
                sel.mask[i] = (uint8_t)(random_in(3) != 0);
        }
        sel.active = sel.floating = true;
        sel.transparent = random_in(3) == 0;
        sel.key = RED;
        sel.hole_color = BLUE;
        sel.hole = random_in(2) ? gfx_rect_make(random_in(40), random_in(30), 1 + random_in(30),
                                                1 + random_in(20))
                                : gfx_rect_make(0, 0, 0, 0);
        for (int move = 0; move < 4; move++) {
            sel.rect = gfx_rect_make(random_in(90) - 20, random_in(70) - 20, 1 + random_in(60),
                                     1 + random_in(40));
            if (random_in(3) == 0)
                sel.rect.w = pw, sel.rect.h = ph;           /* not stretched */
            struct target t;
            target_init(&t, &img, &h);
            selection_redraw(&sel, &t);
            CHECK(t.error == 0);
        }
        /* The rule, for the last place. */
        for (int32_t y = 0; y < want.height; y++)
            for (int32_t x = 0; x < want.width; x++) {
                uint32_t p = pixel(&original, x, y);
                if (gfx_rect_contains(sel.hole, x, y))
                    p = BLUE;
                if (gfx_rect_contains(sel.rect, x, y)) {
                    int64_t sx = (int64_t)(x - sel.rect.x) * pw / sel.rect.w;
                    int64_t sy = (int64_t)(y - sel.rect.y) * ph / sel.rect.h;
                    uint32_t q = pixel(&sel.pixels, (int32_t)sx, (int32_t)sy);
                    if ((!masked || sel.mask[sy * pw + sx]) && !(sel.transparent && q == RED))
                        p = q;
                }
                set_pixel(&want, x, y, p);
            }
        if (!same(&img, &want))
            printf("paint selftest: selection drawn wrong in round %d (%dx%d to %d,%d %dx%d)\n",
                   round, (int)pw, (int)ph, (int)sel.rect.x, (int)sel.rect.y, (int)sel.rect.w,
                   (int)sel.rect.h);
        CHECK(same(&img, &want));
        history_cancel(&h, &img);
        CHECK(same(&img, &original));
        selection_free(&sel);
        history_free(&h);
        gfx_surface_free(&img);
        gfx_surface_free(&original);
        gfx_surface_free(&want);
    }
    return true;
}

static bool test_selection(void)
{
    struct history h;
    history_init(&h);
    struct gfx_surface img, original;
    CHECK(image_new(&img, 100, 80, WHITE) == 0);
    random_picture(&img);
    CHECK(copy_of(&img, &original));
    struct selection sel;
    memset(&sel, 0, sizeof sel);
    CHECK(selection_set_rect(&sel, &img, gfx_rect_make(10, 10, 20, 15)));
    CHECK(selection_contains(&sel, 10, 10) && selection_contains(&sel, 29, 24));
    CHECK(!selection_contains(&sel, 30, 24) && !selection_contains(&sel, 9, 10));

    /* Lift, move 30 right and 40 down in steps (a drag), put down. */
    CHECK(history_begin(&h, &img, "Move selection", true) == 0);
    CHECK(selection_lift(&sel, &img, true, BLUE) == 0);
    struct target t;
    for (int step = 1; step <= 10; step++) {
        sel.rect.x = 10 + 3 * step;
        sel.rect.y = 10 + 4 * step;
        history_restore_drawn(&h, &img);
        target_init(&t, &img, &h);
        selection_draw(&sel, &t);
    }
    history_commit(&h);
    for (int32_t y = 0; y < 15; y++)
        for (int32_t x = 0; x < 20; x++)
            CHECK(pixel(&img, 40 + x, 50 + y) == pixel(&original, 10 + x, 10 + y));
    for (int32_t y = 10; y < 25; y++)
        for (int32_t x = 10; x < 30; x++)
            CHECK(pixel(&img, x, y) == BLUE);           /* the hole: colour 2 */
    CHECK(pixel(&img, 9, 9) == pixel(&original, 9, 9));
    CHECK(history_undo(&h, &img) == 0 && same(&img, &original));
    selection_free(&sel);

    /* A free-form selection: a triangle. */
    struct fpoint tri[3] = { { 10, 10 }, { 60, 10 }, { 10, 60 } };
    CHECK(selection_set_lasso(&sel, &img, tri, 3));
    CHECK(selection_contains(&sel, 12, 12));
    CHECK(!selection_contains(&sel, 55, 55));
    CHECK(sel.rect.x >= 10 && sel.rect.x + sel.rect.w <= 61);
    /* Delete it (fill with colour 2): only the triangle changes. */
    CHECK(history_begin(&h, &img, "Delete", false) == 0);
    target_init(&t, &img, &h);
    t.color = RED;
    selection_fill(&sel, &t);
    history_commit(&h);
    CHECK(pixel(&img, 12, 12) == RED && pixel(&img, 55, 55) == pixel(&original, 55, 55));
    CHECK(history_undo(&h, &img) == 0 && same(&img, &original));
    /* Invert it: now the rest is selected. */
    CHECK(selection_invert(&sel, &img) == 0);
    CHECK(!selection_contains(&sel, 12, 12) && selection_contains(&sel, 55, 55));
    CHECK(selection_contains(&sel, 99, 79));
    selection_free(&sel);
    CHECK(sel.mask == NULL && !sel.active);

    history_free(&h);
    gfx_surface_free(&img);
    gfx_surface_free(&original);
    return true;
}

/* -------------------------------------------------------------- zooming -- */

static bool test_zoom(void)
{
    for (int32_t z = ZOOM_MIN; z <= ZOOM_MAX; z++) {
        for (int k = 0; k < 300; k++) {
            int32_t origin = random_in(2000) - 1000;
            int64_t c = random_in(20000) - 1000;
            int32_t s = zoom_from_canvas(c, origin, z);
            if (z >= ZOOM_ONE)
                CHECK(zoom_to_canvas(s, origin, z) == c);    /* every picture pixel */
            int32_t w = origin + random_in(20000) - 1000;
            int64_t back = zoom_to_canvas(w, origin, z);
            if (z <= ZOOM_ONE)
                CHECK(zoom_from_canvas(back, origin, z) == w);   /* every window pixel */
            /* The window pixel always lies inside its picture pixel. */
            CHECK(zoom_from_canvas(back, origin, z) <= w &&
                  w < zoom_from_canvas(back + 1, origin, z));
        }
        CHECK(zoom_from_permille(zoom_to_permille(z)) == z);
    }
    CHECK(zoom_to_permille(ZOOM_ONE) == 500);
    CHECK(zoom_to_permille(ZOOM_MIN) == 0 && zoom_to_permille(ZOOM_MAX) == 1000);
    CHECK(zoom_from_permille(5000) == ZOOM_MAX);

    /* The rendering puts each picture pixel where the maps say. */
    struct gfx_surface img, screen;
    CHECK(image_new(&img, 37, 23, WHITE) == 0);
    random_picture(&img);
    CHECK(image_new(&screen, 400, 300, BLACK) == 0);
    static const int32_t zooms[] = { 1, 3, 5, 8, 12, 32, 64 };
    for (size_t i = 0; i < sizeof zooms / sizeof zooms[0]; i++) {
        int32_t z = zooms[i], ox = 7 - (int32_t)i * 5, oy = 3;
        gfx_clear(&screen, BLACK);
        view_render_canvas(&screen, gfx_surface_rect(&screen), ox, oy, z, &img);
        for (int k = 0; k < 500; k++) {
            int32_t sx = random_in(400), sy = random_in(300);
            int32_t cx = zoom_to_canvas(sx, ox, z), cy = zoom_to_canvas(sy, oy, z);
            uint32_t want = cx >= 0 && cy >= 0 && cx < img.width && cy < img.height
                                ? pixel(&img, cx, cy) : BLACK;
            CHECK(pixel(&screen, sx, sy) == want);
        }
    }
    gfx_surface_free(&img);
    gfx_surface_free(&screen);
    return true;
}

/* ---------------------------------------------------------------- files -- */

/* How many entries the test folder has. */
static int entries(void)
{
    int h = file_open(TEST_DIR, FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return -1;
    struct file_entry e;
    int n = 0;
    while (dir_read(h, &e) > 0)
        n++;
    handle_close(h);
    return n;
}

static bool test_files(void)
{
    struct gfx_surface img, back;
    CHECK(image_new(&img, 123, 45, WHITE) == 0);   /* odd width: row padding */
    random_picture(&img);
    char detail[300];
    int bits;
    uint64_t size;
    for (int b = 24; b <= 32; b += 8) {
        CHECK(picture_save(&img, TEST_DIR "/round.bmp", b, NULL, detail, sizeof detail) == 0);
        struct file_info info;
        CHECK(file_stat(TEST_DIR "/round.bmp", &info) == 0);
        CHECK(info.size == picture_file_size(123, 45, b));
        CHECK(picture_load(TEST_DIR "/round.bmp", &back, &bits, &size, detail,
                           sizeof detail) == 0);
        CHECK(bits == b && size == info.size);
        CHECK(same(&img, &back));
        gfx_surface_free(&back);
    }
    CHECK(entries() == 1);

    /* The chooser's way (TK5d): written into a handle, loaded from one. */
    {
        int out = file_open(TEST_DIR "/handle.bmp", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        CHECK(out >= 0);
        CHECK(picture_write(out, &img, PICTURE_BMP, 24, NULL) == 0);
        handle_close(out);
        int in = file_open(TEST_DIR "/handle.bmp", FILE_READ);
        CHECK(in >= 0);
        CHECK(picture_load_handle(in, "handle.bmp", &back, &bits, &size, detail,
                                  sizeof detail) == 0);
        handle_close(in);
        CHECK(bits == 24 && size == picture_file_size(123, 45, 24) && same(&img, &back));
        gfx_surface_free(&back);
        /* An empty file: refused with a sentence. */
        out = file_open(TEST_DIR "/handle.bmp", FILE_WRITE | FILE_TRUNCATE);
        CHECK(out >= 0);
        handle_close(out);
        in = file_open(TEST_DIR "/handle.bmp", FILE_READ);
        CHECK(in >= 0);
        CHECK(picture_load_handle(in, "handle.bmp", &back, &bits, &size, detail,
                                  sizeof detail) < 0 && detail[0] != '\0');
        handle_close(in);
        CHECK(file_delete(TEST_DIR "/handle.bmp") == 0);
    }

    /* The safe save failing at each step: the old file is intact and no
     * temporary or backup file is left. */
    struct gfx_surface other;
    CHECK(image_new(&other, 10, 10, RED) == 0);
    for (int step = 1; step <= 3; step++) {
        paint_save_fail_step = step;
        CHECK(picture_save(&other, TEST_DIR "/round.bmp", 24, NULL, detail, sizeof detail) < 0);
        CHECK(detail[0] != '\0');
        paint_save_fail_step = 0;
        CHECK(picture_load(TEST_DIR "/round.bmp", &back, &bits, &size, detail,
                           sizeof detail) == 0);
        CHECK(same(&img, &back));
        gfx_surface_free(&back);
        CHECK(entries() == 1);
    }
    /* Saving a new file failing: nothing at all is left. */
    paint_save_fail_step = 1;
    CHECK(picture_save(&other, TEST_DIR "/new.bmp", 24, NULL, detail, sizeof detail) < 0);
    paint_save_fail_step = 0;
    CHECK(entries() == 1);
    /* Real errors. */
    CHECK(picture_save(&other, TEST_DIR "/no/such/folder.bmp", 24, NULL, detail,
                       sizeof detail) < 0);
    CHECK(picture_save(&other, TEST_DIR, 24, NULL, detail, sizeof detail) < 0);
    CHECK(entries() == 1);
    /* Replacing works. */
    CHECK(picture_save(&other, TEST_DIR "/round.bmp", 24, NULL, detail, sizeof detail) == 0);
    CHECK(picture_load(TEST_DIR "/round.bmp", &back, &bits, &size, detail, sizeof detail) == 0);
    CHECK(same(&other, &back));
    gfx_surface_free(&back);
    file_delete(TEST_DIR "/round.bmp");
    gfx_surface_free(&img);
    gfx_surface_free(&other);
    return true;
}

/* --------------------------------------------------------- out of memory -- */

static bool test_out_of_memory(void)
{
    struct gfx_surface img, original, out;
    CHECK(image_new(&img, 150, 100, WHITE) == 0);
    random_picture(&img);
    CHECK(copy_of(&img, &original));
    char detail[300];
    int bits;
    uint64_t size;
    CHECK(picture_save(&img, TEST_DIR "/oom.bmp", 24, NULL, detail, sizeof detail) == 0);

    /* Picture operations: fail, or succeed - never half. */
    for (int n = 0; n < 8; n++) {
        paint_fail_after = n;
        memset(&out, 0, sizeof out);
        int a = image_resized(&img, 333, 77, &out);
        paint_fail_after = -1;
        CHECK(a == 0 || (a == -ENOMEM && out.pixels == NULL));
        gfx_surface_free(&out);
        paint_fail_after = n;
        a = image_skewed(&img, 20, -10, WHITE, &out);
        paint_fail_after = -1;
        CHECK(a == 0 || (a == -ENOMEM && out.pixels == NULL));
        gfx_surface_free(&out);
        paint_fail_after = n;
        a = image_transformed(&img, XFORM_ROTATE_LEFT, &out);
        paint_fail_after = -1;
        CHECK(a == 0 || (a == -ENOMEM && out.pixels == NULL));
        gfx_surface_free(&out);
        paint_fail_after = n;
        a = picture_load(TEST_DIR "/oom.bmp", &out, &bits, &size, detail, sizeof detail);
        paint_fail_after = -1;
        CHECK(a == 0 || (a < 0 && out.pixels == NULL && detail[0] != '\0'));
        gfx_surface_free(&out);
        CHECK(same(&img, &original));
    }

    /* Drawing with undo: whatever fails, the history stays consistent -
     * undo gives back exactly the picture before, or there is no undo. */
    for (int n = 0; n < 40; n++) {
        struct history h;
        history_init(&h);
        gfx_blit(&img, 0, 0, &original, gfx_surface_rect(&original));
        paint_fail_after = n;
        int begun = history_begin(&h, &img, "Fill", false);
        if (begun == 0) {
            struct target t;
            target_init(&t, &img, &h);
            t.color = RED;
            raster_line(&t, TIP_ROUND, 9, 0, 0, 149, 99);
            raster_flood_fill(&t, 75, 50);
            history_commit(&h);
        }
        paint_fail_after = -1;
        if (history_can_undo(&h)) {
            CHECK(history_undo(&h, &img) == 0);
            CHECK(same(&img, &original));
        }
        /* A live step that fails to save a tile draws nothing there. */
        gfx_blit(&img, 0, 0, &original, gfx_surface_rect(&original));
        paint_fail_after = n;
        if (history_begin(&h, &img, "Rectangle", true) == 0) {
            struct target t;
            target_init(&t, &img, &h);
            t.color = BLUE;
            raster_fill_rect(&t, gfx_rect_make(0, 0, 150, 100));
            history_cancel(&h, &img);
        }
        paint_fail_after = -1;
        CHECK(same(&img, &original));
        history_free(&h);
    }

    /* The selection: lifting fails cleanly. */
    for (int n = 0; n < 4; n++) {
        struct selection sel;
        memset(&sel, 0, sizeof sel);
        struct fpoint tri[3] = { { 10, 10 }, { 60, 10 }, { 10, 60 } };
        paint_fail_after = n;
        bool made = selection_set_lasso(&sel, &img, tri, 3);
        int lifted = made ? selection_lift(&sel, &img, true, WHITE) : -ENOMEM;
        paint_fail_after = -1;
        CHECK(lifted == 0 || lifted == -ENOMEM);
        CHECK(made || !sel.active);
        selection_free(&sel);
        CHECK(same(&img, &original));
    }
    file_delete(TEST_DIR "/oom.bmp");
    gfx_surface_free(&img);
    gfx_surface_free(&original);
    return true;
}

/* ---------------------------------------------------------------- speed -- */

static bool test_speed(int32_t width, int32_t height)
{
    struct gfx_surface img, screen;
    CHECK(image_new(&img, width, height, WHITE) == 0);
    CHECK(image_new(&screen, 1280, 800, BLACK) == 0);
    for (int32_t y = 0; y < height; y += 7)
        for (int32_t x = 0; x < width; x += 3)
            set_pixel(&img, x, y, gfx_rgb((uint32_t)x & 0xFF, (uint32_t)y & 0xFF, 0x80));

    /* The visible part at 100%, 12.5% (all of it) and 800%. */
    static const int32_t zooms[] = { ZOOM_ONE, ZOOM_MIN, ZOOM_MAX };
    uint64_t render_ms[3];
    for (int i = 0; i < 3; i++) {
        uint64_t start = uptime_ms();
        for (int frame = 0; frame < 10; frame++)
            view_render_canvas(&screen, gfx_surface_rect(&screen), -frame * 13, -frame * 7,
                               zooms[i], &img);
        render_ms[i] = (uptime_ms() - start + 5) / 10;
    }
    /* A fill of (nearly) everything, with undo. */
    struct history h;
    history_init(&h);
    CHECK(history_begin(&h, &img, "Fill", false) == 0);
    struct target t;
    target_init(&t, &img, &h);
    t.color = RED;
    uint64_t start = uptime_ms();
    int64_t filled = raster_flood_fill(&t, 1, 1);
    uint64_t fill_ms = uptime_ms() - start;
    history_commit(&h);
    CHECK(filled > (int64_t)width * height / 2);
    start = uptime_ms();
    CHECK(history_undo(&h, &img) == 0);
    uint64_t undo_ms = uptime_ms() - start;
    CHECK(pixel(&img, 1, 1) == WHITE);
    history_free(&h);

    /* Select all, then move the floating selection 10 times by (5, 3):
     * what every pointer move of the drag does (tools.c redraw_live). */
    int32_t ix = width / 2 / 3 * 3, iy = height / 2 / 7 * 7;     /* a coloured pixel */
    uint32_t corner = pixel(&img, 0, 0), inside = pixel(&img, ix, iy);
    CHECK(corner != WHITE && inside != WHITE);
    struct selection sel;
    memset(&sel, 0, sizeof sel);
    history_init(&h);
    CHECK(selection_set_rect(&sel, &img, gfx_surface_rect(&img)));
    CHECK(history_begin(&h, &img, "Move", true) == 0);
    CHECK(selection_lift(&sel, &img, true, WHITE) == 0);
    start = uptime_ms();
    for (int move = 0; move < 10; move++) {
        sel.rect.x += 5;
        sel.rect.y += 3;
        target_init(&t, &img, &h);
        selection_redraw(&sel, &t);
        CHECK(t.error == 0);
    }
    uint64_t move_ms = (uptime_ms() - start + 5) / 10;
    /* The picture shows the hole at the top-left and the pixels moved. */
    CHECK(pixel(&img, 0, 0) == WHITE && pixel(&img, 50, 30) == corner);
    CHECK(pixel(&img, ix + 50, iy + 30) == inside);
    history_cancel(&h, &img);
    selection_free(&sel);
    CHECK(pixel(&img, 0, 0) == corner && pixel(&img, ix, iy) == inside);
    printf("paint selftest: %dx%d: one frame %lu ms at 100%%, %lu ms at 12.5%%, %lu ms at "
           "800%%; fill %lu ms, undo %lu ms; a select-all move %lu ms\n", (int)width,
           (int)height, (unsigned long)render_ms[0], (unsigned long)render_ms[1],
           (unsigned long)render_ms[2], (unsigned long)fill_ms, (unsigned long)undo_ms,
           (unsigned long)move_ms);
    /* Generous bounds (an emulator without acceleration is slow); they
     * catch something going quadratic, not a few milliseconds. */
    CHECK(render_ms[0] < 1000 && render_ms[1] < 3000 && render_ms[2] < 1000);
    CHECK(fill_ms < 20000 && undo_ms < 5000 && move_ms < 3000);
    history_free(&h);
    gfx_surface_free(&img);
    gfx_surface_free(&screen);
    return true;
}

/* ------------------------------------------------------------------ run -- */

/* `paint --selftest save PATH N`: save a random picture made from N (the
 * same N, the same file) to PATH with the real safe save, and exit 0 or
 * 1. The kernel's power-cut test (src/proc/safe_save_test.c) runs it with
 * the disk's writes cut at many places. */
static int save_only(const char *path, const char *number)
{
    uint32_t n = 0;
    for (const char *c = number; *c >= '0' && *c <= '9'; c++)
        n = n * 10 + (uint32_t)(*c - '0');
    seed = 12345u + n * 7919u;
    struct gfx_surface img;
    if (image_new(&img, 160 + (int32_t)(seed % 64), 120, WHITE) < 0)
        return 1;
    random_picture(&img);
    char detail[300];
    int err = picture_save(&img, path, 24, NULL, detail, sizeof detail);
    if (err < 0)
        printf("paint: %s\n", detail);
    gfx_surface_free(&img);
    return err < 0 ? 1 : 0;
}


/* ------------------------------------------------------------ the window -- */

/*
 * THE WINDOW, headless (main.c's scenes): the same app kui_run shows,
 * driven the way a person and an agent drive it - the platform's key
 * events (the canvas takes them raw, as kui_run hands them over), kui's
 * pointer events at the elements' places, and kui_act from an agent.
 */
static uint64_t win_time = 1000;

static void win_step(kui_app *a)
{
    /* two frames a millisecond apart, as kui_run gives them (a focus asked
     * for before its element was laid out lands in the second) */
    win_time += 1;
    paint_scene_step(a, win_time);
    win_time += 1;
    paint_scene_step(a, win_time);
}

static void win_key_event(kui_app *a, uint32_t key, uint32_t codepoint, uint32_t mods,
                          uint32_t action)
{
    win_time += 5;
    struct input_event in = { .type = INPUT_EVENT_KEY, .action = (uint8_t)action, .key = key,
                              .codepoint = codepoint, .modifiers = (uint16_t)mods,
                              .time_ms = win_time };
    if (!kui_app_raw_key(a, &in, sizeof in) && action != KEY_ACTION_RELEASE) {
        uint32_t kmods = 0;
        uint32_t k = kui_key_of_event(&in, sizeof in, &kmods);
        if (k != 0) {
            struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = k,
                                   .modifiers = kmods, .time_ms = win_time };
            kui_app_event(a, &e);
        }
        if (codepoint >= 0x20 && !(mods & (MOD_CTRL | MOD_LEFT_ALT))) {
            char bytes[8];
            size_t n = gfx_utf8_encode(codepoint, bytes);
            struct kui_event t = { .size = sizeof t, .kind = KUI_EV_TEXT, .text = bytes,
                                   .text_len = (uint32_t)n, .time_ms = win_time };
            kui_app_event(a, &t);
        }
    }
    win_step(a);
}

static void win_key(kui_app *a, uint32_t key, uint32_t mods)
{
    win_key_event(a, key, 0, mods, KEY_ACTION_PRESS);
}

static void win_chord(kui_app *a, char letter, uint32_t mods)
{
    win_key_event(a, (uint32_t)(KEY_A + (letter - 'a')), (uint32_t)letter, mods,
                  KEY_ACTION_PRESS);
}

static void win_type(kui_app *a, const char *text)
{
    for (const char *p = text; *p != '\0'; p++)
        win_key_event(a, *p >= 'a' && *p <= 'z' ? (uint32_t)(KEY_A + (*p - 'a')) : 0,
                      (uint8_t)*p, 0, KEY_ACTION_PRESS);
}

static void win_pointer(kui_app *a, uint32_t kind, int32_t x, int32_t y, uint32_t button,
                        int32_t delta, uint32_t mods, uint64_t gap)
{
    win_time += gap;
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = button,
                           .delta = delta, .modifiers = mods, .time_ms = win_time };
    kui_app_event(a, &e);
    win_step(a);
}

static void win_click_at(kui_app *a, int32_t x, int32_t y, uint32_t button)
{
    win_pointer(a, KUI_EV_POINTER_MOVE, x, y, 0, 0, 0, 600);
    win_pointer(a, KUI_EV_POINTER_DOWN, x, y, button, 0, 0, 1);
    win_pointer(a, KUI_EV_POINTER_UP, x, y, button, 0, 0, 1);
}

static bool win_click_button(kui_app *a, kui_id id, uint32_t button)
{
    struct gfx_rect r = { 0 };
    if (!kui_rect_of(kui_app_ui(a), id, &r) || r.w <= 0 || r.h <= 0)
        return false;
    win_click_at(a, r.x + r.w / 2, r.y + r.h / 2, button);
    return true;
}

static bool win_click(kui_app *a, kui_id id)
{
    return win_click_button(a, id, 1);
}

static int win_act(kui_app *a, kui_id id, enum kui_action what, enum kui_source source)
{
    int r = kui_act(kui_app_ui(a), id, what, source, source == KUI_SOURCE_AGENT ? 7 : 0);
    win_step(a);
    return r;
}

/* Set a field's text as the person would have typed it. */
static int win_field(kui_app *a, kui_id id, const char *text)
{
    int r = kui_act_text(kui_app_ui(a), id, text, strlen(text), KUI_SOURCE_PERSON, 0);
    win_step(a);
    return r;
}

static bool win_meaning_has(kui_app *a, const char *what)
{
    static char meaning[256 * 1024];
    size_t n = kui_meaning(kui_app_ui(a), meaning, sizeof meaning);
    if (n == 0 || n >= sizeof meaning)
        return false;
    meaning[n] = '\0';
    return strstr(meaning, what) != NULL;
}

/* Where picture pixel (x, y) is in the window. */
static bool picture_point(kui_app *a, int32_t x, int32_t y, int32_t *wx, int32_t *wy)
{
    struct gfx_rect r;
    if (!kui_rect_of(kui_app_ui(a), ui_canvas_id(), &r))
        return false;
    *wx = r.x + view_from_canvas_x(x) + app.view.zoom / 16;
    *wy = r.y + view_from_canvas_y(y) + app.view.zoom / 16;
    return true;
}

/* The chooser's answer, as the desktop gives it. */
static bool win_chosen(kui_app *a, int handle_or_error, const char *path)
{
    struct kui_msg m = { .size = sizeof m, .msg = MSG_CHOOSER, .source = KUI_SOURCE_PROGRAM,
                         .what = KUI_WHAT_CHOSEN, .value = handle_or_error,
                         .last = app.scene_requests, .text = path,
                         .text_len = path != NULL ? (uint32_t)strlen(path) : 0 };
    bool ok = kui_app_deliver(a, &m);
    win_step(a);
    return ok;
}

static bool win_saved(kui_app *a, int status)
{
    struct kui_msg m = { .size = sizeof m, .msg = MSG_CHOOSER, .source = KUI_SOURCE_PROGRAM,
                         .what = KUI_WHAT_SAVED, .value = status, .last = app.scene_requests };
    bool ok = kui_app_deliver(a, &m);
    win_step(a);
    return ok;
}

static bool win_drop(kui_app *a, uint32_t phase, const char *path)
{
    const char *paths[1] = { path };
    struct wm_drag_info d = { .id = 5, .x = 300, .y = 300, .actions = WM_DRAG_COPY,
                              .action = WM_DRAG_COPY, .count = 1, .paths = paths };
    struct kui_msg m = { .size = sizeof m, .msg = MSG_DROP, .source = KUI_SOURCE_PERSON,
                         .what = KUI_WHAT_DROP, .last = phase, .value = 5, .raw = &d,
                         .raw_size = sizeof d };
    bool ok = kui_app_deliver(a, &m);
    win_step(a);
    return ok;
}

/* A small picture on the test folder (for the chooser and drops). */
static bool write_picture(const char *path, int32_t w, int32_t h, uint32_t color)
{
    struct gfx_surface img;
    char detail[200];
    if (image_new(&img, w, h, color) < 0)
        return false;
    int err = picture_save(&img, path, 24, NULL, detail, sizeof detail);
    gfx_surface_free(&img);
    return err == 0;
}

static bool test_window(void)
{
    kui_app *a = NULL;
    CHECK(paint_scene_open(&a, true) == 0);
    kui_ui *ui = kui_app_ui(a);
    win_step(a);

    /* The canvas has the keys; the title and the meaning tree say what
     * the picture is. */
    CHECK(kui_focused(ui) == ui_canvas_id());
    CHECK(strcmp(kui_app_title(a), "Untitled - Paint") == 0);
    CHECK(win_meaning_has(a, "Untitled, 800 \xC3\x97 500 pixels"));
    CHECK(win_meaning_has(a, "tool Pencil"));
    CHECK(win_meaning_has(a, "Nothing selected"));

    /* Drawing with the pointer: a pencil line, then Ctrl+Z takes it back. */
    int32_t x0, y0, x1, y1;
    CHECK(picture_point(a, 100, 100, &x0, &y0) && picture_point(a, 200, 120, &x1, &y1));
    win_pointer(a, KUI_EV_POINTER_MOVE, x0, y0, 0, 0, 0, 600);
    win_pointer(a, KUI_EV_POINTER_DOWN, x0, y0, 1, 0, 0, 1);
    win_pointer(a, KUI_EV_POINTER_MOVE, x1, y1, 0, 0, 0, 5);
    win_pointer(a, KUI_EV_POINTER_UP, x1, y1, 1, 0, 0, 5);
    CHECK(history_modified(&app.hist));
    CHECK(gfx_get_pixel(&app.img, 150, 110) == gfx_rgb(0, 0, 0) ||
          gfx_get_pixel(&app.img, 150, 109) == gfx_rgb(0, 0, 0) ||
          gfx_get_pixel(&app.img, 150, 111) == gfx_rgb(0, 0, 0));
    CHECK(strcmp(kui_app_title(a), "*Untitled - Paint") == 0);
    win_chord(a, 'z', MOD_LEFT_CTRL);
    CHECK(!history_modified(&app.hist));
    win_chord(a, 'y', MOD_LEFT_CTRL);
    CHECK(history_modified(&app.hist));
    win_chord(a, 'z', MOD_LEFT_CTRL);

    /* The tools by a click (the keys come back to the picture), the
     * colours by the palette: the chosen slot, a right-click colour 2. */
    CHECK(win_click(a, ui_tool_id(TOOL_FILL)) && app.tool == TOOL_FILL);
    CHECK(kui_focused(ui) == ui_canvas_id() || kui_focused(ui) == ui_tool_id(TOOL_FILL));
    CHECK(win_click(a, ui_swatch_id(3)) && app.color[0] == (palette[3] & 0xFFFFFFu));
    CHECK(win_click_button(a, ui_swatch_id(5), 3) && app.color[1] == (palette[5] & 0xFFFFFFu));
    CHECK(win_click(a, ui_slot_id(1)) && app.active_color == 1);
    CHECK(win_click(a, ui_swatch_id(0)) && app.color[1] == (palette[0] & 0xFFFFFFu));
    CHECK(win_click(a, ui_slot_id(0)) && app.active_color == 0);
    /* X swaps them; the fill's right-click fills with colour 2. */
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    uint32_t c1 = app.color[0], c2 = app.color[1];
    win_key_event(a, KEY_X, 'x', 0, KEY_ACTION_PRESS);
    CHECK(app.color[0] == c2 && app.color[1] == c1);
    win_key_event(a, KEY_X, 'x', 0, KEY_ACTION_PRESS);
    CHECK(picture_point(a, 700, 470, &x0, &y0));
    win_click_at(a, x0, y0, 3);
    CHECK(gfx_get_pixel(&app.img, 700, 470) == (app.color[1] | 0xFF000000u) ||
          (gfx_get_pixel(&app.img, 700, 470) & 0xFFFFFFu) == app.color[1]);
    CHECK(!app.context_open);
    win_chord(a, 'z', MOD_LEFT_CTRL);
    /* kui 1.3's buttons. A right-drag with the pencil draws in colour 2,
     * one undo step, and no menu follows. */
    CHECK(win_click(a, ui_tool_id(TOOL_PENCIL)) && app.tool == TOOL_PENCIL);
    CHECK(app.color[0] != app.color[1]);
    CHECK(picture_point(a, 300, 60, &x0, &y0) && picture_point(a, 400, 60, &x1, &y1));
    win_pointer(a, KUI_EV_POINTER_MOVE, x0, y0, 0, 0, 0, 600);
    win_pointer(a, KUI_EV_POINTER_DOWN, x0, y0, 3, 0, 0, 1);
    win_pointer(a, KUI_EV_POINTER_MOVE, x1, y1, 0, 0, 0, 5);
    win_pointer(a, KUI_EV_POINTER_UP, x1, y1, 3, 0, 0, 5);
    CHECK((gfx_get_pixel(&app.img, 350, 60) & 0xFFFFFFu) == (app.color[1] & 0xFFFFFFu));
    CHECK(!app.context_open && history_modified(&app.hist));
    win_chord(a, 'z', MOD_LEFT_CTRL);
    CHECK(!history_modified(&app.hist));
    /* A right-drag of a rectangle: its outline in colour 2. */
    app.shape_kind = SHAPE_RECT;
    tool_select(TOOL_SHAPE);
    paint_scene_poke(a);
    win_step(a);
    win_pointer(a, KUI_EV_POINTER_MOVE, x0, y0, 0, 0, 0, 600);
    win_pointer(a, KUI_EV_POINTER_DOWN, x0, y0, 3, 0, 0, 1);
    win_pointer(a, KUI_EV_POINTER_MOVE, x1, y1 + 40, 0, 0, 0, 5);
    win_pointer(a, KUI_EV_POINTER_UP, x1, y1 + 40, 3, 0, 0, 5);
    CHECK(app.shape.active && app.shape.swapped && !app.context_open);
    tools_commit();
    CHECK((gfx_get_pixel(&app.img, 350, 60) & 0xFFFFFFu) == (app.color[1] & 0xFFFFFFu));
    win_chord(a, 'z', MOD_LEFT_CTRL);
    CHECK(!history_modified(&app.hist));
    /* With the selection tool, a right-click is the picture's menu. */
    tool_select(TOOL_SELECT_RECT);
    paint_scene_poke(a);
    win_step(a);
    win_click_at(a, x0, y0, 3);
    CHECK(app.context_open);
    win_key(a, KEY_ESCAPE, 0);
    CHECK(!app.context_open);
    /* A middle-drag pans the picture (zoomed in, so there is room). */
    CHECK(win_click(a, ui_tool_id(TOOL_PENCIL)) && app.tool == TOOL_PENCIL);
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    win_key_event(a, KEY_EQUAL, '=', MOD_LEFT_CTRL, KEY_ACTION_PRESS);
    win_key_event(a, KEY_EQUAL, '=', MOD_LEFT_CTRL, KEY_ACTION_PRESS);
    int64_t sx = app.view.scroll_x, sy = app.view.scroll_y;
    CHECK(picture_point(a, 400, 250, &x0, &y0));
    win_pointer(a, KUI_EV_POINTER_MOVE, x0, y0, 0, 0, 0, 600);
    win_pointer(a, KUI_EV_POINTER_DOWN, x0, y0, 2, 0, 0, 1);
    CHECK(app.drag == DRAG_PAN);
    win_pointer(a, KUI_EV_POINTER_MOVE, x0 - 50, y0 - 30, 0, 0, 0, 5);
    CHECK(app.view.scroll_x == sx + 50 && app.view.scroll_y == sy + 30);
    win_pointer(a, KUI_EV_POINTER_UP, x0 - 50, y0 - 30, 2, 0, 0, 5);
    CHECK(app.drag == DRAG_NONE && !history_modified(&app.hist));
    win_key_event(a, KEY_0, '0', MOD_LEFT_CTRL, KEY_ACTION_PRESS);
    CHECK(app.view.zoom == ZOOM_ONE);

    /* Zoom by keys and the slider's buttons. */
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    win_key_event(a, KEY_EQUAL, '=', MOD_LEFT_CTRL, KEY_ACTION_PRESS);
    CHECK(app.view.zoom > ZOOM_ONE);
    win_key_event(a, KEY_0, '0', MOD_LEFT_CTRL, KEY_ACTION_PRESS);
    CHECK(app.view.zoom == ZOOM_ONE);
    CHECK(win_act(a, kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                               kui_key("paint")), kui_key("status")),
                  KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) <= 0);
    CHECK(win_meaning_has(a, "Zoom"));

    /* The menus by keys: Alt+I from the picture, Esc back. */
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    win_chord(a, 'i', MOD_LEFT_ALT);
    CHECK(app.menu_open == 3);
    win_key(a, KEY_ESCAPE, 0);
    CHECK(app.menu_open == -1);
    win_key(a, KEY_F10, 0);
    CHECK(app.menu_open == 0);
    win_key(a, KEY_ESCAPE, 0);
    CHECK(app.menu_open == -1);

    /* AGENTS: they may open a menu but not the File menu's items, Undo,
     * the clipboard or Delete; they may rotate, and the person is told. */
    CHECK(win_act(a, ui_menu_title_id(0), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.menu_open == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_NEW), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(win_act(a, ui_menu_item_id(CMD_SAVE_AS), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(win_act(a, ui_menu_item_id(CMD_EXIT), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(!kui_app_done(a, NULL));
    win_key(a, KEY_ESCAPE, 0);
    CHECK(app.menu_open == -1);
    CHECK(win_act(a, ui_menu_title_id(1), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.menu_open == 1);
    CHECK(win_act(a, ui_menu_item_id(CMD_UNDO), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(win_act(a, ui_menu_item_id(CMD_PASTE_FROM), KUI_ACT_PRESS, KUI_SOURCE_AGENT) ==
          -EACCES);
    CHECK(win_act(a, ui_menu_item_id(CMD_SELECT_ALL), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(tools_has_selection());
    CHECK(win_meaning_has(a, "Selection at 0, 0: 800 \xC3\x97 500 pixels"));
    CHECK(win_act(a, ui_menu_title_id(1), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_DELETE), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(win_act(a, ui_menu_item_id(CMD_COPY), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    win_key(a, KEY_ESCAPE, 0);
    CHECK(tools_cancel() || true);
    tools_commit();
    selection_free(&app.sel);
    app.sel.active = false;
    paint_scene_poke(a);
    CHECK(win_act(a, ui_menu_title_id(3), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_ROTATE_RIGHT), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.img.width == 500 && app.img.height == 800);
    CHECK(strstr(app.status, "An agent rotated the picture") != NULL);
    CHECK(win_meaning_has(a, "An agent rotated the picture"));
    /* (the person takes it back) */
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    win_chord(a, 'z', MOD_LEFT_CTRL);
    CHECK(app.img.width == 800 && app.img.height == 500);
    /* Agents may choose a tool and a colour. */
    CHECK(win_act(a, ui_tool_id(TOOL_ERASER), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.tool == TOOL_ERASER);
    CHECK(win_act(a, ui_swatch_id(7), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.color[0] == (palette[7] & 0xFFFFFFu));

    /* RESIZE: numbers that aren't, a skew out of range, a size too big;
     * then 50% (the ratio kept), one undo step. */
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    win_chord(a, 'w', MOD_LEFT_CTRL);
    CHECK(app.dialog.kind == DIALOG_RESIZE);
    CHECK(kui_focused(ui) == ui_form_field_id(FF_HORIZONTAL));
    CHECK(win_field(a, ui_form_field_id(FF_HORIZONTAL), "abc") == 0);
    CHECK(win_click(a, ui_dialog_button_id(0)));
    CHECK(app.dialog.kind == DIALOG_RESIZE);
    CHECK(strcmp(app.dialog.error, "Type the new size as whole numbers.") == 0);
    CHECK(win_meaning_has(a, "Type the new size as whole numbers."));
    CHECK(win_field(a, ui_form_field_id(FF_HORIZONTAL), "50") == 0);
    CHECK(strcmp(app.dialog.form[FF_VERTICAL], "50") == 0);
    CHECK(app.dialog.error[0] == '\0');
    CHECK(win_field(a, ui_form_field_id(FF_SKEW_H), "95") == 0);
    CHECK(win_click(a, ui_dialog_button_id(0)));
    CHECK(strcmp(app.dialog.error, "The skew must be between -89 and 89 degrees.") == 0);
    CHECK(win_field(a, ui_form_field_id(FF_SKEW_H), "0") == 0);
    CHECK(win_click(a, ui_form_option_id(OPT_PIXELS)) && !app.dialog.percent);
    CHECK(strcmp(app.dialog.form[FF_HORIZONTAL], "800") == 0);
    CHECK(win_field(a, ui_form_field_id(FF_HORIZONTAL), "90000") == 0);
    CHECK(win_click(a, ui_dialog_button_id(0)));
    CHECK(strncmp(app.dialog.error, "That is too big", 15) == 0);
    CHECK(win_click(a, ui_form_option_id(OPT_PERCENT)) && app.dialog.percent);
    CHECK(win_field(a, ui_form_field_id(FF_HORIZONTAL), "50") == 0);
    CHECK(win_click(a, ui_dialog_button_id(0)));
    CHECK(app.dialog.kind == DIALOG_NONE);
    CHECK(app.img.width == 400 && app.img.height == 250);
    CHECK(kui_focused(ui) == ui_canvas_id());
    win_chord(a, 'z', MOD_LEFT_CTRL);
    CHECK(app.img.width == 800 && app.img.height == 500);

    /* PROPERTIES: 0 and too big refused; an agent may change the size,
     * and the person is told. */
    win_chord(a, 'e', MOD_LEFT_CTRL);
    CHECK(app.dialog.kind == DIALOG_PROPERTIES);
    CHECK(win_field(a, ui_form_field_id(FF_WIDTH), "0") == 0);
    win_key(a, KEY_ENTER, 0);
    CHECK(strcmp(app.dialog.error, "The width and height must be at least 1 pixel.") == 0);
    CHECK(win_field(a, ui_form_field_id(FF_WIDTH), "9000") == 0);
    win_key(a, KEY_ENTER, 0);
    CHECK(strncmp(app.dialog.error, "That is too big", 15) == 0);
    CHECK(win_field(a, ui_form_field_id(FF_WIDTH), "-") == 0);
    win_key(a, KEY_ENTER, 0);
    CHECK(strcmp(app.dialog.error, "Type the width and height as whole numbers.") == 0);
    CHECK(win_field(a, ui_form_field_id(FF_WIDTH), "640") == 0);
    CHECK(win_act(a, ui_dialog_button_id(0), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.dialog.kind == DIALOG_NONE && app.img.width == 640);
    CHECK(strstr(app.status, "An agent changed the picture's size") != NULL);
    win_chord(a, 'z', MOD_LEFT_CTRL);
    CHECK(app.img.width == 800);

    /* kui's scroll bars (1.4): zoomed in, both show. A press on the track
     * pages (nine tenths of the view), the thumb drags and the picture
     * follows, the up ends the drag; the room and the bars are kui's. */
    int32_t zoom_was = app.view.zoom;
    view_zoom_at(32, 0, 0);
    paint_scene_poke(a);
    win_step(a);
    view_scroll_to(0, 0);
    win_step(a);
    struct gfx_rect cr;
    CHECK(kui_rect_of(ui, ui_canvas_id(), &cr));
    struct kui_scrollbar *vb = &app.view.vbar;
    CHECK(!gfx_rect_empty(vb->rect) && !gfx_rect_empty(app.view.hbar.rect));
    CHECK(vb->rect.w == kui_scaled(KUI_SCROLLBAR_ROOM, app.scale));
    CHECK(app.view.hbar.across && !vb->across && vb->position == 0);
    struct gfx_rect th = kui_scrollbar_thumb(vb, app.scale);
    CHECK(!gfx_rect_empty(th));
    int32_t bx = cr.x + vb->rect.x + vb->rect.w / 2;
    int64_t range = vb->total - vb->visible;
    win_click_at(a, bx, cr.y + th.y + th.h + 10, 1);
    CHECK(app.view.scroll_y == (vb->page < range ? vb->page : range) && app.view.scroll_y > 0);
    CHECK(vb->position == app.view.scroll_y && app.drag == DRAG_NONE);
    win_pointer(a, KUI_EV_POINTER_MOVE, bx, cr.y + vb->rect.y + 1, 0, 0, 0, 600);
    win_pointer(a, KUI_EV_POINTER_DOWN, bx, cr.y + vb->rect.y + 1, 1, 0, 0, 1);
    win_pointer(a, KUI_EV_POINTER_UP, bx, cr.y + vb->rect.y + 1, 1, 0, 0, 1);
    CHECK(app.view.scroll_y == 0);                         /* a page back */
    th = kui_scrollbar_thumb(vb, app.scale);
    int32_t ty = cr.y + th.y + th.h / 2;
    win_pointer(a, KUI_EV_POINTER_MOVE, bx, ty, 0, 0, 0, 600);
    CHECK(vb->hot == KUI_SCROLLBAR_THUMB);
    win_pointer(a, KUI_EV_POINTER_DOWN, bx, ty, 1, 0, 0, 1);
    CHECK(vb->dragging && app.drag == DRAG_THUMB);
    win_pointer(a, KUI_EV_POINTER_MOVE, bx, ty + 40, 0, 0, 0, 5);
    CHECK(app.view.scroll_y > 0 && vb->position == app.view.scroll_y);
    win_pointer(a, KUI_EV_POINTER_MOVE, bx, ty + 100000, 0, 0, 0, 5);
    CHECK(app.view.scroll_y == range);                     /* to the end, no further */
    win_pointer(a, KUI_EV_POINTER_UP, bx, ty + 100000, 1, 0, 0, 5);
    CHECK(!vb->dragging && app.drag == DRAG_NONE);
    view_zoom_at(zoom_was, 0, 0);
    view_scroll_to(0, 0);
    paint_scene_poke(a);
    win_step(a);

    /* EDIT COLOURS: a hex typed, OK: colour 1; a bad hex changes nothing. */
    CHECK(win_act(a, ui_menu_title_id(3), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_EDIT_COLORS), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    CHECK(app.dialog.kind == DIALOG_COLORS && app.dialog.which == 0);
    CHECK(win_field(a, ui_form_field_id(FF_HEX), "#zz0000") == 0);
    CHECK(app.dialog.rgb == app.color[0]);
    CHECK(win_field(a, ui_form_field_id(FF_HEX), "#FF8000") == 0);
    CHECK(app.dialog.rgb == 0xFF8000u);
    CHECK(strcmp(app.dialog.form[FF_RED], "255") == 0 &&
          strcmp(app.dialog.form[FF_GREEN], "128") == 0);
    CHECK(win_field(a, ui_form_field_id(FF_RED), "300") == 0);   /* out of range: kept */
    CHECK(app.dialog.rgb == 0xFF8000u);
    CHECK(win_click(a, ui_dialog_button_id(0)));
    CHECK(app.dialog.kind == DIALOG_NONE && app.color[0] == 0xFF8000u);
    /* The square: a click picks saturation and value. */
    CHECK(win_act(a, ui_menu_title_id(3), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_EDIT_COLORS), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    struct gfx_rect sq;
    CHECK(kui_rect_of(ui, ui_color_square_id(), &sq));
    win_click_at(a, sq.x + 1, sq.y + 1, 1);       /* top-left: (nearly) white */
    if ((app.dialog.rgb & 0xF0F0F0u) != 0xF0F0F0u)
        printf("paint selftest: the square's corner gave %06x\n", app.dialog.rgb);
    CHECK((app.dialog.rgb & 0xF0F0F0u) == 0xF0F0F0u);
    win_key(a, KEY_ESCAPE, 0);
    CHECK(app.dialog.kind == DIALOG_NONE && app.color[0] == 0xFF8000u);

    /* UNSAVED CHANGES: the question is the person's alone. */
    tools_select_all();
    tools_delete_selection();
    paint_scene_poke(a);
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    win_chord(a, 'n', MOD_LEFT_CTRL);
    CHECK(app.dialog.kind == DIALOG_MESSAGE && app.dialog.purpose == PURPOSE_ASK_SAVE);
    CHECK(win_act(a, ui_dialog_button_id(1), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == -EACCES);
    CHECK(app.dialog.kind == DIALOG_MESSAGE);
    win_type(a, "c");                       /* C: Cancel */
    CHECK(app.dialog.kind == DIALOG_NONE && history_modified(&app.hist));
    /* The window's X: the same question, which stays. */
    struct kui_msg close = { .size = sizeof close, .msg = MSG_CLOSE,
                             .source = KUI_SOURCE_PERSON };
    CHECK(kui_app_deliver(a, &close));
    win_step(a);
    CHECK(app.dialog.purpose == PURPOSE_ASK_SAVE && !kui_app_done(a, NULL));
    win_type(a, "c");

    /* THE FILE CHOOSER, played by the test. Refused: a notice. */
    app.scene_chooser = true;
    app.scene_chooser_error = -EIO;
    win_chord(a, 'n', MOD_LEFT_CTRL);
    win_type(a, "d");                       /* Don't save: a new picture */
    CHECK(app.dialog.kind == DIALOG_NONE && !history_modified(&app.hist));
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    win_chord(a, 'o', MOD_LEFT_CTRL);
    CHECK(app.dialog.kind == DIALOG_MESSAGE && app.dialog.purpose == PURPOSE_NOTICE);
    CHECK(strncmp(app.dialog.text, "The file chooser can't be shown", 31) == 0);
    win_key(a, KEY_ENTER, 0);
    CHECK(app.dialog.kind == DIALOG_NONE);
    /* It failed: a notice; the person cancelled: nothing. */
    app.scene_chooser_error = 0;
    win_chord(a, 'o', MOD_LEFT_CTRL);
    CHECK(strncmp(app.scene_log, "choose open", 11) == 0);
    CHECK(win_chosen(a, -EIO, NULL));
    CHECK(app.dialog.purpose == PURPOSE_NOTICE &&
          strncmp(app.dialog.text, "The file chooser failed", 23) == 0);
    win_key(a, KEY_ENTER, 0);
    win_chord(a, 'o', MOD_LEFT_CTRL);
    CHECK(win_chosen(a, -ECANCELED, NULL));
    CHECK(app.dialog.kind == DIALOG_NONE);
    /* A file that isn't a picture (hostile bytes): a notice, the picture
     * stays. */
    static const char junk[] = "BM this is not a bitmap at all";
    int jh = file_open(TEST_DIR "/junk.bmp", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(jh >= 0);
    CHECK(file_write(jh, junk, sizeof junk - 1) == (long)(sizeof junk - 1));
    handle_close(jh);
    win_chord(a, 'o', MOD_LEFT_CTRL);
    int h = file_open(TEST_DIR "/junk.bmp", FILE_READ);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/junk.bmp"));
    CHECK(app.dialog.purpose == PURPOSE_NOTICE && app.img.width == 800);
    win_key(a, KEY_ENTER, 0);
    /* A good one opens. */
    CHECK(write_picture(TEST_DIR "/small.bmp", 30, 20, gfx_rgb(0x10, 0x20, 0x30)));
    win_chord(a, 'o', MOD_LEFT_CTRL);
    h = file_open(TEST_DIR "/small.bmp", FILE_READ);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/small.bmp"));
    CHECK(app.dialog.kind == DIALOG_NONE && app.img.width == 30 && app.img.height == 20);
    CHECK(strcmp(kui_app_title(a), "small.bmp - Paint") == 0);
    /* Save as under a .gif name: dropped, said, the file untouched. */
    win_chord(a, 's', MOD_LEFT_CTRL | MOD_LEFT_SHIFT);
    CHECK(strncmp(app.scene_log, "choose save", 11) == 0 && strstr(app.scene_log, "small.bmp"));
    h = file_open(TEST_DIR "/out.gif", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/out.gif"));
    CHECK(strcmp(app.scene_log, "save finish drop") == 0);
    CHECK(win_saved(a, -EINVAL));
    CHECK(app.dialog.purpose == PURPOSE_NOTICE && strstr(app.dialog.text, "BMP and PNG"));
    win_key(a, KEY_ENTER, 0);
    /* A good Save as: written, committed, then the picture has its name. */
    win_chord(a, 's', MOD_LEFT_CTRL | MOD_LEFT_SHIFT);
    file_delete(TEST_DIR "/out.bmp");
    h = file_open(TEST_DIR "/out.bmp", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/out.bmp"));
    CHECK(strcmp(app.scene_log, "save finish commit") == 0);
    CHECK(win_saved(a, 0));
    CHECK(strcmp(app.path, TEST_DIR "/out.bmp") == 0);
    CHECK(strcmp(kui_app_title(a), "out.bmp - Paint") == 0);
    struct gfx_surface back;
    int bits;
    uint64_t size;
    char detail[200];
    CHECK(picture_load(TEST_DIR "/out.bmp", &back, &bits, &size, detail, sizeof detail) == 0);
    CHECK(back.width == 30 && back.height == 20);
    gfx_surface_free(&back);
    /* A stale answer (another request) is ignored. */
    h = file_open(TEST_DIR "/small.bmp", FILE_READ);
    CHECK(h >= 0);
    struct kui_msg stale = { .size = sizeof stale, .msg = MSG_CHOOSER,
                             .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_CHOSEN,
                             .value = h, .last = 99, .text = "/x.bmp", .text_len = 6 };
    CHECK(kui_app_deliver(a, &stale));
    CHECK(strcmp(app.path, TEST_DIR "/out.bmp") == 0);

    /* PASTE FROM: the picture comes as a selection (the person's only). */
    CHECK(win_act(a, ui_menu_title_id(1), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_PASTE_FROM), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    h = file_open(TEST_DIR "/small.bmp", FILE_READ);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/small.bmp"));
    CHECK(tools_has_selection());
    tools_commit();

    /* A DROPPED picture opens; a text file is refused. */
    CHECK(write_picture(TEST_DIR "/dropped.bmp", 12, 34, gfx_rgb(0xFF, 0, 0)));
    CHECK(win_drop(a, KUI_DROP_ENTER, TEST_DIR "/notes.txt"));
    CHECK(strstr(app.status, "one picture at a time") != NULL);
    CHECK(win_drop(a, KUI_DROP_DROP, TEST_DIR "/notes.txt"));
    CHECK(app.img.width == 30);
    CHECK(win_drop(a, KUI_DROP_ENTER, TEST_DIR "/dropped.bmp"));
    CHECK(win_drop(a, KUI_DROP_DROP, TEST_DIR "/dropped.bmp"));
    if (app.dialog.purpose == PURPOSE_ASK_SAVE)
        win_type(a, "d");
    CHECK(app.img.width == 12 && app.img.height == 34);

    /* FULL SCREEN: F11, and any key ends it. */
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    win_key(a, KEY_F11, 0);
    CHECK(app.full_screen);
    win_key(a, KEY_A, 0);
    CHECK(!app.full_screen);

    /* Exit (nothing unsaved): done. */
    win_chord(a, 'q', MOD_LEFT_CTRL);
    CHECK(kui_app_done(a, NULL));
    paint_scene_close(a);
    file_delete(TEST_DIR "/junk.bmp");
    file_delete(TEST_DIR "/small.bmp");
    file_delete(TEST_DIR "/out.gif");
    file_delete(TEST_DIR "/out.bmp");
    file_delete(TEST_DIR "/dropped.bmp");
    return true;
}

/* --------------------------------------------------- audit 18's fixes -- */

/* A pencil line across the picture, as the person draws it. */
static bool win_stroke(kui_app *a, int32_t px0, int32_t py0, int32_t px1, int32_t py1)
{
    int32_t x0, y0, x1, y1;
    if (!picture_point(a, px0, py0, &x0, &y0) || !picture_point(a, px1, py1, &x1, &y1))
        return false;
    win_pointer(a, KUI_EV_POINTER_MOVE, x0, y0, 0, 0, 0, 600);
    win_pointer(a, KUI_EV_POINTER_DOWN, x0, y0, 1, 0, 0, 1);
    win_pointer(a, KUI_EV_POINTER_MOVE, x1, y1, 0, 0, 0, 5);
    win_pointer(a, KUI_EV_POINTER_UP, x1, y1, 1, 0, 0, 5);
    return true;
}

/* An 8-bit (paletted) BMP of w x h in grey levels, by hand. */
static bool write_bmp8(const char *path, int32_t w, int32_t h)
{
    uint8_t file[14 + 40 + 256 * 4 + 64 * 64];
    uint32_t row = ((uint32_t)w + 3) & ~3u, size = 14 + 40 + 1024 + row * (uint32_t)h;
    if (w > 64 || h > 64)
        return false;
    memset(file, 0, sizeof file);
    uint8_t *p = file;
    p[0] = 'B'; p[1] = 'M';
    memcpy(p + 2, &size, 4);
    uint32_t v = 14 + 40 + 1024;
    memcpy(p + 10, &v, 4);
    v = 40;
    memcpy(p + 14, &v, 4);
    memcpy(p + 18, &w, 4);
    memcpy(p + 22, &h, 4);
    p[26] = 1;
    p[28] = 8;
    v = 256;
    memcpy(p + 46, &v, 4);
    for (int i = 0; i < 256; i++) {
        p[54 + 4 * i] = p[55 + 4 * i] = p[56 + 4 * i] = (uint8_t)i;
    }
    for (int32_t y = 0; y < h; y++)
        for (int32_t x = 0; x < w; x++)
            p[54 + 1024 + (uint32_t)y * row + (uint32_t)x] = (uint8_t)(x * 16 + y);
    int out = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (out < 0)
        return false;
    bool ok = file_write(out, file, size) == (long)size;
    handle_close(out);
    return ok;
}

/* What the file at path is, by its first bytes. */
static enum gfx_image_format file_format(const char *path)
{
    uint8_t head[16];
    int in = file_open(path, FILE_READ);
    if (in < 0)
        return GFX_FORMAT_UNKNOWN;
    long n = file_read(in, head, sizeof head);
    handle_close(in);
    return n > 0 ? gfx_image_sniff(head, (size_t)n) : GFX_FORMAT_UNKNOWN;
}

/* M5, L8: PNG saved (the core); a name Paint can't save refused before
 * anything is written; a small BMP's depth reported. */
static bool test_png_files(void)
{
    CHECK(picture_format_of("/a/b.png") == PICTURE_PNG);
    CHECK(picture_format_of("B.PNG") == PICTURE_PNG);
    CHECK(picture_format_of("x.Bmp") == PICTURE_BMP);
    CHECK(picture_format_of("photo.jpg") == PICTURE_UNSAVED);
    CHECK(picture_format_of("photo") == PICTURE_UNSAVED);
    CHECK(picture_format_of(".png") == PICTURE_UNSAVED);
    CHECK(picture_format_of("dir.png/x") == PICTURE_UNSAVED);

    struct gfx_surface img, back, other;
    CHECK(image_new(&img, 123, 45, WHITE) == 0);
    random_picture(&img);
    char detail[300];
    int bits;
    uint64_t size, written = 0;
    CHECK(picture_save(&img, TEST_DIR "/round.png", 24, &written, detail, sizeof detail) == 0);
    struct file_info info;
    CHECK(file_stat(TEST_DIR "/round.png", &info) == 0 && info.size == written && written > 0);
    CHECK(file_format(TEST_DIR "/round.png") == GFX_FORMAT_PNG);
    CHECK(picture_load(TEST_DIR "/round.png", &back, &bits, &size, detail,
                       sizeof detail) == 0);
    CHECK(paint_last_format == GFX_FORMAT_PNG && bits == 24 && size == info.size);
    CHECK(same(&img, &back));
    gfx_surface_free(&back);
    /* The chooser's way: into a handle. */
    int out = file_open(TEST_DIR "/handle.png", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(out >= 0);
    CHECK(picture_write(out, &img, PICTURE_PNG, 24, &written) == 0 && written > 0);
    handle_close(out);
    CHECK(picture_load(TEST_DIR "/handle.png", &back, &bits, &size, detail, sizeof detail) == 0);
    CHECK(size == written && same(&img, &back));
    gfx_surface_free(&back);
    CHECK(file_delete(TEST_DIR "/handle.png") == 0);
    /* A failing PNG save leaves the old file whole, nothing else. */
    CHECK(image_new(&other, 10, 10, RED) == 0);
    for (int step = 1; step <= 3; step++) {
        paint_save_fail_step = step;
        CHECK(picture_save(&other, TEST_DIR "/round.png", 24, NULL, detail, sizeof detail) < 0);
        paint_save_fail_step = 0;
        CHECK(picture_load(TEST_DIR "/round.png", &back, &bits, &size, detail,
                           sizeof detail) == 0);
        CHECK(same(&img, &back));
        gfx_surface_free(&back);
        CHECK(entries() == 1);
    }
    /* JPEG and GIF: refused with the true reason, nothing written. */
    CHECK(picture_save(&img, TEST_DIR "/photo.jpg", 24, &written, detail, sizeof detail) ==
          -EINVAL);
    CHECK(written == 0 && strstr(detail, "BMP and PNG") != NULL);
    CHECK(strstr(detail, "no PNG") == NULL);
    CHECK(entries() == 1);
    CHECK(file_delete(TEST_DIR "/round.png") == 0);
    /* L8: an 8-bit BMP says so (its bits), and saves as 24-bit. */
    CHECK(write_bmp8(TEST_DIR "/grey8.bmp", 5, 3));
    CHECK(picture_load(TEST_DIR "/grey8.bmp", &back, &bits, &size, detail, sizeof detail) == 0);
    CHECK(bits == 8 && back.width == 5 && back.height == 3);
    gfx_surface_free(&back);
    CHECK(file_delete(TEST_DIR "/grey8.bmp") == 0);
    gfx_surface_free(&img);
    gfx_surface_free(&other);
    return true;
}

/* M5, L2, L8 in the window: an opened PNG saved in place as a PNG; Save
 * as .png through the chooser; a .jpg name refused with the true reason;
 * a new file named x.jpg asks for a name; an 8-bit BMP is said. */
static bool test_png_window(void)
{
    kui_app *a = NULL;
    CHECK(paint_scene_open(&a, true) == 0);
    app.scene_chooser = true;
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    /* Save as under a .png name: written as a PNG, committed. */
    win_chord(a, 's', MOD_LEFT_CTRL | MOD_LEFT_SHIFT);
    CHECK(strncmp(app.scene_log, "choose save", 11) == 0);
    file_delete(TEST_DIR "/w.png");
    int h = file_open(TEST_DIR "/w.png", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/w.png"));
    CHECK(strcmp(app.scene_log, "save finish commit") == 0);
    CHECK(win_saved(a, 0));
    CHECK(strcmp(app.path, TEST_DIR "/w.png") == 0 && !history_modified(&app.hist));
    CHECK(file_format(TEST_DIR "/w.png") == GFX_FORMAT_PNG);
    struct file_info info;
    CHECK(file_stat(TEST_DIR "/w.png", &info) == 0 && app.file_size == info.size);
    /* Drawn on, then Ctrl+S: the PNG is replaced by a PNG, in place. */
    CHECK(win_stroke(a, 100, 100, 300, 140));
    CHECK(history_modified(&app.hist));
    win_chord(a, 's', MOD_LEFT_CTRL);
    CHECK(app.dialog.kind == DIALOG_NONE && !history_modified(&app.hist));
    CHECK(strncmp(app.status, "Saved", 5) == 0);
    CHECK(file_format(TEST_DIR "/w.png") == GFX_FORMAT_PNG);
    struct gfx_surface back;
    int bits;
    uint64_t size;
    char detail[300];
    CHECK(picture_load(TEST_DIR "/w.png", &back, &bits, &size, detail, sizeof detail) == 0);
    CHECK(same(&app.img, &back));
    gfx_surface_free(&back);
    /* A .jpg name: dropped, and the notice says what Paint saves. */
    win_chord(a, 's', MOD_LEFT_CTRL | MOD_LEFT_SHIFT);
    h = file_open(TEST_DIR "/w.jpg", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/w.jpg"));
    CHECK(strcmp(app.scene_log, "save finish drop") == 0);
    CHECK(win_saved(a, -EINVAL));
    CHECK(app.dialog.purpose == PURPOSE_NOTICE && strstr(app.dialog.text, "BMP and PNG"));
    CHECK(strstr(app.dialog.text, "no PNG") == NULL);
    win_key(a, KEY_ENTER, 0);
    CHECK(strcmp(app.path, TEST_DIR "/w.png") == 0);
    /* The typed Save as: .jpg refused with the same reason. */
    app.scene_chooser = false;
    win_chord(a, 's', MOD_LEFT_CTRL | MOD_LEFT_SHIFT);
    CHECK(app.dialog.kind == DIALOG_PROMPT && app.dialog.purpose == PURPOSE_SAVE_AS);
    CHECK(win_field(a, ui_dialog_field_id(), TEST_DIR "/typed.jpg") == 0);
    win_key(a, KEY_ENTER, 0);
    CHECK(app.dialog.purpose == PURPOSE_SAVE_AS && strstr(app.dialog.error, "BMP and PNG"));
    win_key(a, KEY_ESCAPE, 0);
    CHECK(app.dialog.kind == DIALOG_NONE);
    /* L2: a new file named on the command line as x.jpg (it doesn't
     * exist): Save asks for a name, suggests x.png, writes nothing. */
    strlcpy(app.path, TEST_DIR "/new.jpg", sizeof app.path);
    app.file_size = 0;
    app.scene_chooser = true;
    CHECK(win_stroke(a, 50, 50, 90, 60));
    win_chord(a, 's', MOD_LEFT_CTRL);
    CHECK(strncmp(app.scene_log, "choose save", 11) == 0 && strstr(app.scene_log, "new.png"));
    CHECK(file_stat(TEST_DIR "/new.jpg", &info) == -ENOENT);
    CHECK(win_chosen(a, -ECANCELED, NULL));
    app.scene_chooser = false;
    win_chord(a, 's', MOD_LEFT_CTRL);
    CHECK(app.dialog.purpose == PURPOSE_SAVE_AS && strstr(app.dialog.field, "new.png"));
    win_key(a, KEY_ESCAPE, 0);
    CHECK(file_stat(TEST_DIR "/new.jpg", &info) == -ENOENT);
    /* L8: an 8-bit BMP opened is said, and its save says 24-bit. */
    CHECK(write_bmp8(TEST_DIR "/grey8.bmp", 6, 4));
    win_chord(a, 'n', MOD_LEFT_CTRL);
    if (app.dialog.purpose == PURPOSE_ASK_SAVE)
        win_type(a, "d");
    app.scene_chooser = true;
    win_chord(a, 'o', MOD_LEFT_CTRL);
    h = file_open(TEST_DIR "/grey8.bmp", FILE_READ);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/grey8.bmp"));
    CHECK(app.img.width == 6 && strstr(app.status, "8 bits a pixel") != NULL);
    CHECK(win_stroke(a, 0, 0, 5, 3));
    win_chord(a, 's', MOD_LEFT_CTRL);
    CHECK(strstr(app.status, "as a 24-bit BMP") != NULL);
    CHECK(picture_load(TEST_DIR "/grey8.bmp", &back, &bits, &size, detail, sizeof detail) == 0);
    CHECK(bits == 24);
    gfx_surface_free(&back);
    paint_scene_close(a);
    file_delete(TEST_DIR "/w.png");
    file_delete(TEST_DIR "/w.jpg");
    file_delete(TEST_DIR "/grey8.bmp");
    return true;
}

/* M1: the chooser is not modal; what the person drew while it was up is
 * not thrown away by its answer. */
static bool test_chooser_changes(void)
{
    kui_app *a = NULL;
    CHECK(paint_scene_open(&a, true) == 0);
    app.scene_chooser = true;
    CHECK(write_picture(TEST_DIR "/m1.bmp", 30, 20, gfx_rgb(0x10, 0x20, 0x30)));
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    /* Nothing unsaved: Ctrl+O asks the chooser at once; the person draws
     * on; the answer comes - the question comes first. */
    CHECK(!history_modified(&app.hist));
    win_chord(a, 'o', MOD_LEFT_CTRL);
    CHECK(strncmp(app.scene_log, "choose open", 11) == 0);
    CHECK(win_stroke(a, 100, 100, 300, 140));
    CHECK(history_modified(&app.hist));
    int h = file_open(TEST_DIR "/m1.bmp", FILE_READ);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/m1.bmp"));
    CHECK(app.dialog.purpose == PURPOSE_ASK_SAVE);
    CHECK(app.img.width == 800 && history_modified(&app.hist));
    win_type(a, "c");                       /* Cancel: the drawing stays */
    CHECK(app.dialog.kind == DIALOG_NONE && app.img.width == 800 && history_can_undo(&app.hist));
    /* The same, and "Don't save": the chosen picture opens. */
    win_chord(a, 'o', MOD_LEFT_CTRL);
    win_type(a, "d");                       /* the unsaved stroke may go */
    CHECK(strncmp(app.scene_log, "choose open", 11) == 0);
    CHECK(win_stroke(a, 100, 200, 300, 240));
    h = file_open(TEST_DIR "/m1.bmp", FILE_READ);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/m1.bmp"));
    CHECK(app.dialog.purpose == PURPOSE_ASK_SAVE);
    win_type(a, "d");
    CHECK(app.img.width == 30 && !history_modified(&app.hist));
    /* Nothing drawn meanwhile: it opens at once, as before. */
    win_chord(a, 'o', MOD_LEFT_CTRL);
    h = file_open(TEST_DIR "/m1.bmp", FILE_READ);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/m1.bmp"));
    CHECK(app.dialog.kind == DIALOG_NONE && app.img.width == 30);
    /* Save first, then New: drawn on between the write and SAVED - New
     * asks again instead of throwing the stroke away. */
    win_chord(a, 'n', MOD_LEFT_CTRL);
    CHECK(app.dialog.kind == DIALOG_NONE && app.img.width == 800);
    CHECK(win_stroke(a, 10, 10, 200, 40));
    win_chord(a, 'n', MOD_LEFT_CTRL);
    CHECK(app.dialog.purpose == PURPOSE_ASK_SAVE);
    win_type(a, "s");                       /* Untitled: the Save chooser */
    CHECK(strncmp(app.scene_log, "choose save", 11) == 0);
    file_delete(TEST_DIR "/m1-saved.bmp");
    h = file_open(TEST_DIR "/m1-saved.bmp", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(h >= 0);
    CHECK(win_chosen(a, h, TEST_DIR "/m1-saved.bmp"));
    CHECK(strcmp(app.scene_log, "save finish commit") == 0);
    CHECK(win_stroke(a, 10, 300, 200, 340));    /* while "Saving..." */
    CHECK(win_saved(a, 0));
    CHECK(app.dialog.purpose == PURPOSE_ASK_SAVE);
    CHECK(app.img.width == 800 && history_modified(&app.hist));
    win_type(a, "c");
    CHECK(app.dialog.kind == DIALOG_NONE && history_modified(&app.hist));
    paint_scene_close(a);
    file_delete(TEST_DIR "/m1.bmp");
    file_delete(TEST_DIR "/m1-saved.bmp");
    return true;
}

/* M2: an agent's change may not push the person's steps out of the undo
 * history. The rule itself (bytes and steps), then the window. */
static bool test_agent_keeps_undo(void)
{
    struct history h;
    history_init(&h);
    struct step steps[3];
    memset(steps, 0, sizeof steps);
    steps[0].bytes = steps[1].bytes = 60u * 1024 * 1024;
    steps[2].bytes = 10u * 1024 * 1024;         /* a redo step */
    h.steps = steps;
    h.count = 3;
    h.position = 2;
    CHECK(history_keeps_undo(&h, 40u * 1024 * 1024));     /* 160 MB: fits */
    CHECK(!history_keeps_undo(&h, 41u * 1024 * 1024));    /* would drop step 0 */
    h.position = 0;
    CHECK(history_keeps_undo(&h, 500u * 1024 * 1024));    /* nothing to lose */
    h.position = HISTORY_MAX_STEPS;
    h.steps = NULL;
    CHECK(!history_keeps_undo(&h, 1));                    /* (only counted) */
    memset(&h, 0, sizeof h);

    kui_app *a = NULL;
    CHECK(paint_scene_open(&a, true) == 0);
    /* The person: a small picture, then flips up to the step limit. */
    win_chord(a, 'e', MOD_LEFT_CTRL);
    CHECK(app.dialog.kind == DIALOG_PROPERTIES);
    CHECK(win_field(a, ui_form_field_id(FF_WIDTH), "20") == 0);
    CHECK(win_field(a, ui_form_field_id(FF_HEIGHT), "10") == 0);
    win_key(a, KEY_ENTER, 0);
    CHECK(app.img.width == 20 && app.img.height == 10);
    while (app.hist.position < HISTORY_MAX_STEPS)
        command_run(CMD_FLIP_HORIZONTAL);
    CHECK(app.hist.position == HISTORY_MAX_STEPS);
    CHECK(strcmp(app.hist.steps[0].name, "Canvas size") == 0);
    paint_scene_poke(a);
    /* An agent's flip would push "Canvas size" out: refused, said. */
    struct gfx_surface before;
    CHECK(copy_of(&app.img, &before));
    CHECK(win_act(a, ui_menu_title_id(3), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_FLIP_VERTICAL), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(same(&app.img, &before) && app.hist.position == HISTORY_MAX_STEPS);
    CHECK(strcmp(app.hist.steps[0].name, "Canvas size") == 0);
    CHECK(strstr(app.status, "earlier changes") != NULL);
    CHECK(win_meaning_has(a, "earlier changes"));
    /* Its rotation of a selection: the same. */
    CHECK(win_act(a, ui_menu_title_id(1), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_SELECT_ALL), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(tools_has_selection());
    CHECK(win_act(a, ui_menu_title_id(3), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_ROTATE_180), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(same(&app.img, &before) && !app.sel.floating && !app.hist.open);
    CHECK(app.hist.position == HISTORY_MAX_STEPS && strstr(app.status, "earlier changes"));
    tools_cancel();
    /* The person's own flip is never refused (the oldest step goes). */
    command_run(CMD_FLIP_VERTICAL);
    CHECK(!same(&app.img, &before) && strcmp(app.hist.steps[0].name, "Flip") == 0);
    /* After one undo there is room (the redo step goes): allowed. */
    CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
    win_chord(a, 'z', MOD_LEFT_CTRL);
    CHECK(app.hist.position == HISTORY_MAX_STEPS - 1);
    CHECK(win_act(a, ui_menu_title_id(3), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(win_act(a, ui_menu_item_id(CMD_FLIP_VERTICAL), KUI_ACT_PRESS, KUI_SOURCE_AGENT) == 0);
    CHECK(app.hist.position == HISTORY_MAX_STEPS && strstr(app.status, "An agent flipped"));
    gfx_surface_free(&before);
    paint_scene_close(a);
    return true;
}

/* M6: a skewed free-form selection: the corners the skew adds are not
 * selected, whatever colour 2 is (white: the default). */
static bool test_skew_mask(void)
{
    kui_app *a = NULL;
    CHECK(paint_scene_open(&a, true) == 0);
    static const uint32_t colour2[2] = { 0xFFFFFFu, 0x000080u };
    for (int round = 0; round < 2; round++) {
        app.color[1] = colour2[round];
        tool_select(TOOL_SELECT_FREE);
        static const struct fpoint diamond[] = {
            { 200, 100 }, { 300, 200 }, { 200, 300 }, { 100, 200 },
        };
        CHECK(selection_set_lasso(&app.sel, &app.img, diamond, 4));
        CHECK(app.sel.mask != NULL);
        paint_scene_poke(a);
        CHECK(win_act(a, ui_canvas_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM) == 0);
        win_chord(a, 'w', MOD_LEFT_CTRL);
        CHECK(app.dialog.kind == DIALOG_RESIZE);
        CHECK(win_field(a, ui_form_field_id(FF_SKEW_H), "30") == 0);
        CHECK(win_click(a, ui_dialog_button_id(0)));
        CHECK(app.dialog.kind == DIALOG_NONE && app.sel.floating && app.sel.mask != NULL);
        int32_t w = app.sel.pixels.width, h = app.sel.pixels.height;
        CHECK(w > 201);                         /* it was skewed */
        const uint8_t *m = app.sel.mask;
        CHECK(m[0] == 0 && m[w - 1] == 0);
        CHECK(m[(size_t)(h - 1) * w] == 0 && m[(size_t)(h - 1) * w + w - 1] == 0);
        CHECK(m[(size_t)(h / 2) * w + w / 2] == 1);     /* the middle stays */
        tools_cancel();
    }
    paint_scene_close(a);
    return true;
}

/* L3 (text): a big text box dragged far past the picture is drawn, not
 * refused as "not enough memory"; the clipboard's failures say what they
 * were. */
static bool test_honest_errors(void)
{
    char text[200];
    clipboard_problem_text(-EINVAL, "paste", text, sizeof text);
    CHECK(strstr(text, "damaged") != NULL && strstr(text, "memory") == NULL);
    clipboard_problem_text(-EACCES, "paste", text, sizeof text);
    CHECK(strstr(text, "refused") != NULL && strstr(text, "memory") == NULL);
    clipboard_problem_text(-ENOMEM, "copy", text, sizeof text);
    CHECK(strstr(text, "memory") != NULL);

    kui_app *a = NULL;
    CHECK(paint_scene_open(&a, true) == 0);
    CHECK(win_act(a, ui_tool_id(TOOL_TEXT), KUI_ACT_PRESS, KUI_SOURCE_PERSON) == 0);
    app.text_size = text_sizes[TEXT_SIZE_COUNT - 1];        /* scaled up */
    int32_t x0, y0;
    CHECK(picture_point(a, 20, 20, &x0, &y0));
    win_pointer(a, KUI_EV_POINTER_MOVE, x0, y0, 0, 0, 0, 600);
    win_pointer(a, KUI_EV_POINTER_DOWN, x0, y0, 1, 0, 0, 1);
    win_pointer(a, KUI_EV_POINTER_MOVE, x0 + 300, y0 + 200, 0, 0, 0, 5);
    win_pointer(a, KUI_EV_POINTER_UP, x0 + 300, y0 + 200, 1, 0, 0, 5);
    CHECK(app.text.active);
    win_type(a, "ab");
    /* As a drag at 12.5% can make it: far wider and taller than the
     * picture (a scratch of the whole box would be over 2 GB). */
    app.text.box = gfx_rect_make(20, 20, 50000, 50000);
    app.status[0] = '\0';
    tools_refresh_live();
    CHECK(strstr(app.status, "memory") == NULL && strstr(app.status, "could not") == NULL);
    bool inked = false;
    for (int32_t y = 20; y < 200 && !inked; y++)
        for (int32_t x = 20; x < 300 && !inked; x++)
            inked = (gfx_get_pixel(&app.img, x, y) & 0xFFFFFFu) == 0;
    CHECK(inked);
    tools_cancel();
    paint_scene_close(a);
    return true;
}

/* L7: a paste deleted again changes nothing: no undo step, no "*". */
static bool test_no_op_steps(void)
{
    kui_app *a = NULL;
    CHECK(paint_scene_open(&a, true) == 0);
    CHECK(!history_modified(&app.hist) && !history_can_undo(&app.hist));
    tool_select(TOOL_SELECT_RECT);
    CHECK(selection_set_rect(&app.sel, &app.img, gfx_rect_make(250, 200, 100, 80)));
    command_run(CMD_COPY);
    tools_cancel();
    command_run(CMD_PASTE);
    CHECK(app.sel.floating);
    command_run(CMD_DELETE);
    CHECK(!app.sel.active && !app.hist.open);
    CHECK(!history_modified(&app.hist) && !history_can_undo(&app.hist));
    paint_scene_poke(a);
    CHECK(strcmp(kui_app_title(a), "Untitled - Paint") == 0);
    /* A real change still is one. */
    command_run(CMD_PASTE);
    tools_commit();
    CHECK(history_can_undo(&app.hist));
    paint_scene_close(a);
    return true;
}

/* K573: in a narrow window the Colours group folds last, into a button
 * whose drop-down holds the slots, the palette and Edit colours; a swatch
 * picked there sets the chosen slot's colour and closes the menu. */
static bool test_colours_fold(void)
{
    kui_app *a = NULL;
    CHECK(paint_scene_open(&a, true) == 0);
    if (a == NULL)
        return false;
    paint_scene_size(560, 480);
    win_step(a);
    kui_ui *ui = kui_app_ui(a);
    struct gfx_rect r;
    CHECK(!kui_rect_of(ui, ui_swatch_id(3), &r));       /* the palette left the ribbon */
    CHECK(win_click(a, ui_dropdown_button_id(DROP_GROUP_COLORS)));
    CHECK(app.dropdown == DROP_GROUP_COLORS);
    CHECK(kui_rect_of(ui, ui_menu_swatch_id(3), &r) && r.x + r.w <= 560);
    CHECK(win_click(a, ui_menu_swatch_id(3)) && app.color[0] == (palette[3] & 0xFFFFFFu));
    CHECK(app.dropdown == DROP_NONE);
    /* Colour 2 chosen in the menu, then a swatch sets it. */
    CHECK(win_click(a, ui_dropdown_button_id(DROP_GROUP_COLORS)));
    CHECK(win_click(a, ui_dropdown_item_id(DROP_GROUP_COLORS, 1)) && app.active_color == 1);
    CHECK(win_click(a, ui_dropdown_button_id(DROP_GROUP_COLORS)));
    CHECK(win_click(a, ui_menu_swatch_id(7)) && app.color[1] == (palette[7] & 0xFFFFFFu));
    app.active_color = 0;
    /* Wide again: the palette is back in the ribbon. */
    paint_scene_size(WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
    win_step(a);
    CHECK(kui_rect_of(ui, ui_swatch_id(3), &r));
    paint_scene_close(a);
    return true;
}

static bool test_recent_label(void)
{
    char out[RECENT_LABEL_MAX];
    recent_label(out, sizeof out, 1, "/disk/a.bmp");
    CHECK(strcmp(out, "1  /disk/a.bmp") == 0);
    char path[300];
    memset(path, 'x', sizeof path - 1);
    path[sizeof path - 1] = '\0';
    memcpy(path + sizeof path - 7, "/e.bmp", 6);
    recent_label(out, sizeof out, 2, path);
    CHECK(strlen(out) < sizeof out);
    CHECK(strncmp(out, "2  \xE2\x80\xA6", 6) == 0);
    CHECK(strcmp(out + strlen(out) - 6, "/e.bmp") == 0);
    int64_t v;
    CHECK(parse_number(" 12 ", &v) && v == 12);
    CHECK(parse_number("-5", &v) && v == -5);
    CHECK(!parse_number("", &v) && !parse_number("1 2", &v) && !parse_number("12a", &v));
    CHECK(!parse_number("99999999999", &v));
    char error[160];
    CHECK(!check_size(0, 5, error, sizeof error) && strstr(error, "at least 1"));
    CHECK(!check_size(PAINT_MAX_SIDE + 1, 5, error, sizeof error) && strstr(error, "too big"));
    CHECK(check_size(800, 500, error, sizeof error));
    return true;
}

/* High contrast (TK9, K582): the workspace's ground and the page's edge
 * are the theme's tokens (black, solid white), not the dark theme's
 * greys; the dark and light themes keep theirs. */
static bool test_contrast_workspace(void)
{
    const struct kui_theme *hc = kui_theme_builtin_high_contrast();
    struct view_colors c;
    view_colors(&c, hc, true);
    CHECK(c.ground == (kui_theme_color(hc, KUI_C_WINDOW) | 0xFF000000u));
    CHECK(c.edge == (kui_theme_color(hc, KUI_C_CARD_BORDER) | 0xFF000000u));
    CHECK(c.ink == kui_theme_color(hc, KUI_C_TEXT));
    view_colors(&c, hc, false);                 /* whatever the dark choice says */
    CHECK(c.ground == (kui_theme_color(hc, KUI_C_WINDOW) | 0xFF000000u));
    view_colors(&c, kui_system_theme(true), true);
    CHECK(c.ground == gfx_rgb(0x1B, 0x1B, 0x1D));
    return true;
}

/* The window drawn headless, its pixels hashed: the golden pictures
 * (golden.h). A changed hash is printed with the new number; the picture
 * is looked at (--golden-out) before the number here changes. */
static bool test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[PAINT_SCENE_COUNT] = {
        [PAINT_SCENE_MAIN]       = { "main", 0xfa1e8be1b247c41d },
        [PAINT_SCENE_MAIN_LIGHT] = { "main-light", 0xd4a5a7ea03042800 },
        [PAINT_SCENE_MENU]       = { "menu-image", 0xa9c8705066b5c6b1 },
        [PAINT_SCENE_TEXT_TOOL]  = { "text-tool", 0xac852b8481a826ed },
        [PAINT_SCENE_RESIZE]     = { "resize", 0xcb6ad379a919b55f },
        [PAINT_SCENE_PROPERTIES] = { "properties", 0x46240a90605d9c7b },
        [PAINT_SCENE_COLORS]     = { "colours", 0xa18fe726d9efe7b1 },
        [PAINT_SCENE_SAVE]       = { "save", 0xee1711c045ed3299 },
        [PAINT_SCENE_SAVE_LIGHT] = { "save-light", 0x48665b79e26b2452 },
        [PAINT_SCENE_NARROW]     = { "narrow", 0x1c2964ee9c7848c1 },
    };
    bool ok = true;
    for (int i = 0; i < PAINT_SCENE_COUNT; i++) {
        struct gfx_surface s;
        int r = paint_scene((enum paint_scene)i, &s);
        checks++;
        if (r < 0) {
            printf("paint selftest: scene %s: %s\n", scenes[i].name, error_name(-r));
            ok = false;
            continue;
        }
        checks++;
        if (golden_check("paint", scenes[i].name, &s, scenes[i].expected) < 0)
            ok = false;
        gfx_surface_free(&s);
    }
    return ok;
}

int paint_selftest(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[2], "save") == 0)
        return save_only(argv[3], argv[4]);
    /* --selftest [big] [--golden-out DIR] */
    bool big = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "big") == 0)
            big = true;
        else if (!golden_option(argc, argv, &i)) {
            printf("paint selftest: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    dir_create(TEST_DIR);
    struct {
        const char *name;
        bool (*run)(void);
    } tests[] = {
        { "limits", test_limits },
        { "colours", test_colors },
        { "rasterization", test_raster },
        { "flood fill", test_flood_fill },
        { "undo and redo", test_history },
        { "selection", test_selection },
        { "selection drawn exactly", test_selection_draw_exact },
        { "zoom", test_zoom },
        { "files", test_files },
        { "out of memory", test_out_of_memory },
        { "recent files and numbers", test_recent_label },
        { "the window", test_window },
        { "PNG files", test_png_files },
        { "PNG in the window", test_png_window },
        { "the chooser and changes meanwhile", test_chooser_changes },
        { "agents keep the person's undo", test_agent_keeps_undo },
        { "a skewed free-form selection", test_skew_mask },
        { "honest errors", test_honest_errors },
        { "no-op steps", test_no_op_steps },
        { "colours folded", test_colours_fold },
        { "high contrast workspace", test_contrast_workspace },
        { "pictures", test_pictures },
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++)
        if (!tests[i].run()) {
            printf("paint selftest: test \"%s\" failed\n", tests[i].name);
            failed++;
        }
    if (!(big ? test_speed(4000, 3000) : test_speed(2000, 1500))) {
        printf("paint selftest: test \"speed\" failed\n");
        failed++;
    }
    dir_delete(TEST_DIR);
    printf("paint selftest: %u checks, %s\n", checks, failed ? "FAILED" : "all passed");
    return failed ? 1 : 0;
}
