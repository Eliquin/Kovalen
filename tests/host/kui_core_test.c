/*
 * kui_core_test.c - host checks for Kovalen UI's core (user/kui), built
 * with -Wall -Wextra -Werror and ASan/UBSan (GNUmakefile, kui-host-test).
 *
 *   kui_core_test FONTS.kfp DARK.theme LIGHT.theme [--out DIR]
 *
 * Layout: rows, columns, stacks, grids and scroll areas place children
 * where the rules say, to the pixel, at scale 100 and 150. Ids: stable,
 * distinct, a duplicate reported. The diff: a frame described again
 * unchanged redraws nothing; a change redraws only its element; and -
 * the property everything rests on - painting only the damage after any
 * change gives exactly the pixels of painting everything. Input: clicks,
 * disabled elements, presses released elsewhere, Tab order, Enter,
 * wheel and keyboard scrolling. Actions: by a person, the program and an
 * agent, with their refusals. Limits: every limit refused cleanly. The
 * meaning tree: its exact text. Golden images: the sample window in the
 * dark and light themes at 100% and 150% (--out writes them as BMPs).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "system_prefs.h"
#include "kui/kui.h"
#include "kui/internal.h"
#include "gfx/bmp.h"
#include "gfx/font.h"
#include <pthread.h>
#include <sched.h>
#include "programs/kuitest_sample.h"
#include "programs/kui_examples.h"

bool kui_host_fonts(const char *path);

static int failures;
static const char *out_dir;

#define CHECK(cond, ...) do {                                           \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

static bool rect_is(struct gfx_rect r, int32_t x, int32_t y, int32_t w, int32_t h)
{
    return r.x == x && r.y == y && r.w == w && r.h == h;
}

#define RECT_FMT "%d,%d,%d,%d"
#define RECT_ARGS(r) (int)(r).x, (int)(r).y, (int)(r).w, (int)(r).h

static kui_ui *new_ui(void)
{
    kui_ui *ui = NULL;
    if (kui_create(NULL, &ui) != 0) {
        fprintf(stderr, "kui_create failed\n");
        exit(2);
    }
    return ui;
}

/* The id of a keyed element under the root's first child (a column). */
static kui_id root_id(void)
{
    return kui_child_id(0, kui_key("kui-root"));
}

static struct gfx_rect rect_of(kui_ui *ui, kui_id id)
{
    struct gfx_rect r = { -1, -1, -1, -1 };
    kui_rect_of(ui, id, &r);
    return r;
}

/* ------------------------------------------------------------ surfaces -- */

struct canvas {
    struct gfx_surface s;
    uint32_t *pixels;
};

static void canvas_init(struct canvas *c, int32_t w, int32_t h)
{
    c->pixels = calloc((size_t)w * (size_t)h, sizeof *c->pixels);
    if (c->pixels == NULL || !gfx_surface_init(&c->s, c->pixels, w, h, w))
        exit(2);
}

static uint64_t canvas_hash(const struct canvas *c)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (int32_t i = 0; i < c->s.width * c->s.height; i++)
        for (int b = 0; b < 4; b++) {
            h ^= (c->pixels[i] >> (8 * b)) & 0xFF;
            h *= 0x100000001b3ull;
        }
    return h;
}

static void canvas_write(const struct canvas *c, const char *name)
{
    if (out_dir == NULL)
        return;
    size_t size = gfx_bmp_encoded_size(c->s.width, c->s.height, false);
    void *data = malloc(size);
    char path[512];
    snprintf(path, sizeof path, "%s/%s.bmp", out_dir, name);
    int64_t n = data != NULL ? gfx_bmp_encode(&c->s, gfx_surface_rect(&c->s), false, data, size)
                             : -1;
    FILE *f = fopen(path, "wb");
    if (n <= 0 || f == NULL || fwrite(data, 1, (size_t)n, f) != (size_t)n)
        fprintf(stderr, "can't write %s\n", path);
    if (f != NULL)
        fclose(f);
    free(data);
}

/* ------------------------------------------------------ gfx: lines -- */

/* A line drawn in clipped pieces lands on the pixels of the line drawn
 * whole (gfx_draw_line once cut lines at the clip, so a partial redraw
 * left seams; the kui fuzzer found it). */
static void test_line_clip(void)
{
    static const int32_t lines[][4] = {
        { 0, 0, 42, 132 }, { -50, 7, 140, 61 }, { 95, -20, 3, 90 }, { 10, 63, 80, 0 },
    };
    for (size_t l = 0; l < sizeof lines / sizeof lines[0]; l++) {
        struct canvas whole, parts;
        canvas_init(&whole, 96, 64);
        canvas_init(&parts, 96, 64);
        const int32_t *v = lines[l];
        gfx_draw_line(&whole.s, v[0], v[1], v[2], v[3], 0xFFFFFFFFu);
        for (int32_t y = 0; y < 64; y += 9)
            for (int32_t x = 0; x < 96; x += 13) {
                gfx_set_clip(&parts.s, gfx_rect_make(x, y, 13, 9));
                gfx_draw_line(&parts.s, v[0], v[1], v[2], v[3], 0xFFFFFFFFu);
            }
        CHECK(memcmp(whole.pixels, parts.pixels, 96 * 64 * 4) == 0,
              "line %zu drawn in pieces differs from the line drawn whole", l);
        free(whole.pixels);
        free(parts.pixels);
    }
}

/* ------------------------------------------------------------- layout -- */

static void test_layout(void)
{
    kui_ui *ui = new_ui();
    kui_id col = kui_child_id(root_id(), kui_key("col"));
    kui_begin(ui, 300, 200);
    kui_column(ui, KUI_KEY("col"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(10), .gap = 5) {
        kui_custom(ui, KUI_KEY("a"), .width = KUI_FIXED(50), .height = KUI_FIXED(20));
        kui_custom(ui, KUI_KEY("b"), .width = KUI_GROW, .height = KUI_GROW);
        kui_custom(ui, KUI_KEY("c"), .width = KUI_GROW, .height = KUI_GROW_BY(3));
        kui_row(ui, KUI_KEY("row"), .width = KUI_GROW, .height = KUI_FIXED(30), .gap = 10) {
            kui_custom(ui, KUI_KEY("r1"), .width = KUI_GROW, .height = KUI_GROW);
            kui_custom(ui, KUI_KEY("r2"), .width = KUI_GROW_BY(2), .height = KUI_FIXED(10),
                       .max_width = 100);
            kui_custom(ui, KUI_KEY("r3"), .width = KUI_FIXED(20), .height = KUI_FIXED(10));
        }
    }
    CHECK(kui_end(ui) == 0, "layout frame refused");
    CHECK(rect_is(rect_of(ui, col), 0, 0, 300, 200), "col " RECT_FMT, RECT_ARGS(rect_of(ui, col)));
    struct gfx_rect a = rect_of(ui, kui_child_id(col, kui_key("a")));
    struct gfx_rect b = rect_of(ui, kui_child_id(col, kui_key("b")));
    struct gfx_rect c = rect_of(ui, kui_child_id(col, kui_key("c")));
    kui_id row = kui_child_id(col, kui_key("row"));
    struct gfx_rect r = rect_of(ui, row);
    /* inner height 180; fixed 20 + 30, gaps 15: 115 left, 1:3 -> 28/87 */
    CHECK(rect_is(a, 10, 10, 50, 20), "a " RECT_FMT, RECT_ARGS(a));
    CHECK(rect_is(b, 10, 35, 280, 28), "b " RECT_FMT, RECT_ARGS(b));
    CHECK(rect_is(c, 10, 68, 280, 87), "c " RECT_FMT, RECT_ARGS(c));
    CHECK(rect_is(r, 10, 160, 280, 30), "row " RECT_FMT, RECT_ARGS(r));
    /* row: 280 - 20 fixed - 20 gaps = 240, 1:2 = 80/160, r2 capped at 100 so
     * r1 gets the remaining 140 */
    struct gfx_rect r1 = rect_of(ui, kui_child_id(row, kui_key("r1")));
    struct gfx_rect r2 = rect_of(ui, kui_child_id(row, kui_key("r2")));
    struct gfx_rect r3 = rect_of(ui, kui_child_id(row, kui_key("r3")));
    CHECK(rect_is(r1, 10, 160, 140, 30), "r1 " RECT_FMT, RECT_ARGS(r1));
    CHECK(rect_is(r2, 160, 160, 100, 10), "r2 " RECT_FMT, RECT_ARGS(r2));
    CHECK(rect_is(r3, 270, 160, 20, 10), "r3 " RECT_FMT, RECT_ARGS(r3));

    /* scale 150: every point is 1.5 pixels */
    kui_set_scale(ui, 150);
    kui_begin(ui, 450, 300);
    kui_column(ui, KUI_KEY("col"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(10), .gap = 5)
        kui_custom(ui, KUI_KEY("a"), .width = KUI_FIXED(50), .height = KUI_FIXED(20));
    CHECK(kui_end(ui) == 0, "scaled frame refused");
    a = rect_of(ui, kui_child_id(col, kui_key("a")));
    CHECK(rect_is(a, 15, 15, 75, 30), "scaled a " RECT_FMT, RECT_ARGS(a));

    /* alignment, a stack and a grid */
    kui_set_scale(ui, 100);
    kui_begin(ui, 200, 100);
    kui_stack(ui, KUI_KEY("st"), .width = KUI_GROW, .height = KUI_GROW,
              .align_x = KUI_CENTER, .align_y = KUI_END) {
        kui_custom(ui, KUI_KEY("s1"), .width = KUI_FIXED(40), .height = KUI_FIXED(10));
        kui_custom(ui, KUI_KEY("s2"), .width = KUI_GROW, .height = KUI_FIXED(20));
    }
    CHECK(kui_end(ui) == 0, "stack refused");
    kui_id st = kui_child_id(root_id(), kui_key("st"));
    CHECK(rect_is(rect_of(ui, kui_child_id(st, kui_key("s1"))), 80, 90, 40, 10), "s1 " RECT_FMT,
          RECT_ARGS(rect_of(ui, kui_child_id(st, kui_key("s1")))));
    CHECK(rect_is(rect_of(ui, kui_child_id(st, kui_key("s2"))), 0, 80, 200, 20), "s2");

    kui_begin(ui, 200, 100);
    kui_grid(ui, KUI_KEY("g"), .width = KUI_GROW, .columns = 3, .gap = 10, .pad = KUI_EDGES(5)) {
        for (int i = 0; i < 5; i++)
            kui_custom(ui, KUI_KEY_N("cell", (uint64_t)i), .width = KUI_GROW,
                       .height = KUI_FIXED(i == 1 ? 30 : 10));
    }
    CHECK(kui_end(ui) == 0, "grid refused");
    kui_id g = kui_child_id(root_id(), kui_key("g"));
    /* inner 190, cells (190 - 20) / 3 = 56; first row 30 tall */
    CHECK(rect_is(rect_of(ui, kui_child_id(g, kui_key_n("cell", 2))), 137, 5, 56, 10), "cell 2 "
          RECT_FMT, RECT_ARGS(rect_of(ui, kui_child_id(g, kui_key_n("cell", 2)))));
    CHECK(rect_is(rect_of(ui, kui_child_id(g, kui_key_n("cell", 4))), 71, 45, 56, 10), "cell 4 "
          RECT_FMT, RECT_ARGS(rect_of(ui, kui_child_id(g, kui_key_n("cell", 4)))));
    CHECK(rect_is(rect_of(ui, g), 0, 0, 200, 60), "grid " RECT_FMT, RECT_ARGS(rect_of(ui, g)));

    /* wrapped text: taller when narrower */
    kui_begin(ui, 400, 300);
    kui_column(ui, KUI_KEY("w"), .width = KUI_FIXED(120))
        kui_text(ui, "one two three four five six seven eight nine ten", KUI_KEY("t"),
                 .width = KUI_GROW, .flags = KUI_WRAP);
    CHECK(kui_end(ui) == 0, "wrap refused");
    struct gfx_rect narrow = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("w")),
                                                      kui_key("t")));
    kui_begin(ui, 400, 300);
    kui_column(ui, KUI_KEY("w"), .width = KUI_FIXED(360))
        kui_text(ui, "one two three four five six seven eight nine ten", KUI_KEY("t"),
                 .width = KUI_GROW, .flags = KUI_WRAP);
    CHECK(kui_end(ui) == 0, "wrap refused");
    struct gfx_rect wide = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("w")),
                                                    kui_key("t")));
    CHECK(narrow.w == 120 && wide.w == 360 && narrow.h > wide.h && wide.h > 0,
          "wrap: narrow " RECT_FMT " wide " RECT_FMT, RECT_ARGS(narrow), RECT_ARGS(wide));
    kui_destroy(ui);
}

/* ---------------------------------------------------------------- ids -- */

static void test_ids(void)
{
    CHECK(kui_key("a") != kui_key("b") && kui_key("a") == kui_key("a"), "kui_key");
    CHECK(kui_key_n("r", 1) != kui_key_n("r", 2), "kui_key_n");
    CHECK(kui_key("") != 0 && kui_child_id(0, 0) != 0, "zero ids");
    CHECK(kui_child_id(1, kui_key("x")) != kui_child_id(2, kui_key("x")), "parents differ");

    kui_ui *ui = new_ui();
    kui_begin(ui, 100, 100);
    kui_column(ui) {
        kui_text(ui, "one", KUI_KEY("same"));
        kui_text(ui, "two", KUI_KEY("same"));
    }
    CHECK(kui_end(ui) == -EEXIST, "a duplicate id was not reported");
    CHECK(kui_element_count(ui) == 4, "a duplicate was dropped: %u", kui_element_count(ui));
    kui_destroy(ui);
}

/* ------------------------------------------------------------- the diff -- */

static struct sample state;

static int frame(kui_ui *ui, int32_t w, int32_t h)
{
    kui_begin(ui, w, h);
    sample_view(ui, &state);
    return kui_end(ui);
}

/* Paint only the damage into `inc`; paint everything into a fresh
 * canvas; they must be the same. */
static void check_incremental(kui_ui *ui, struct canvas *inc, const char *what)
{
    kui_paint(ui, &inc->s, false);
    struct canvas full;
    canvas_init(&full, inc->s.width, inc->s.height);
    kui_paint(ui, &full.s, true);
    int32_t total = inc->s.width * inc->s.height, first = -1, count = 0;
    for (int32_t i = 0; i < total; i++)
        if (full.pixels[i] != inc->pixels[i]) {
            if (first < 0)
                first = i;
            count++;
        }
    CHECK(count == 0, "%s: painting the damage differs from painting everything "
          "(%d pixels, the first at %d,%d)", what, (int)count,
          first < 0 ? 0 : (int)(first % inc->s.width), first < 0 ? 0 : (int)(first / inc->s.width));
    free(full.pixels);
}

static uint64_t damage_area(kui_ui *ui)
{
    return gfx_damage_area(kui_damage(ui));
}

static void click(kui_ui *ui, struct gfx_rect r)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE,
                           .x = r.x + r.w / 2, .y = r.y + r.h / 2 };
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_DOWN;
    e.button = 1;
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
}

static uint32_t key(kui_ui *ui, uint32_t k, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = k,
                           .modifiers = mods };
    return kui_event(ui, &e);
}

static kui_id find_by_name(kui_ui *ui, const char *role, const char *name)
{
    /* through the meaning tree: what an agent would do */
    static char text[1 << 16];
    kui_meaning(ui, text, sizeof text);
    char want[160];
    snprintf(want, sizeof want, "%s id=", role);
    char quoted[160];
    snprintf(quoted, sizeof quoted, "name=\"%s\"", name);
    for (char *line = text; line != NULL && *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end != NULL)
            *end = '\0';
        char *at = strstr(line, want);
        if (at != NULL && strstr(line, quoted) != NULL) {
            unsigned long long id = strtoull(at + strlen(want), NULL, 16);
            return (kui_id)id;
        }
        line = end != NULL ? end + 1 : NULL;
    }
    return 0;
}

static void test_diff_and_input(void)
{
    kui_ui *ui = new_ui();
    state = (struct sample){ .count = 0, .rows = 30 };
    struct canvas inc;
    canvas_init(&inc, 640, 400);
    CHECK(frame(ui, 640, 400) == 0, "sample refused");
    check_incremental(ui, &inc, "first frame");

    /* the same description again: nothing to redraw */
    CHECK(frame(ui, 640, 400) == 0, "sample refused");
    CHECK(damage_area(ui) == 0, "an unchanged frame damaged %llu pixels",
          (unsigned long long)damage_area(ui));

    /* click Add: a message from the person */
    kui_id add = find_by_name(ui, "button", "Add");
    CHECK(add != 0, "no Add button in the meaning tree");
    click(ui, rect_of(ui, add));
    struct kui_msg m;
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_ADD && m.source == KUI_SOURCE_PERSON &&
          m.element == add, "click Add: no message");
    CHECK(!kui_message(ui, &m), "a second message");
    check_incremental(ui, &inc, "after hover and press");
    state.count = 1;
    CHECK(frame(ui, 640, 400) == 0, "sample refused");
    /* the count text, the Reset button (now enabled) and the canvas changed:
     * far less than the window */
    uint64_t area = damage_area(ui);
    CHECK(area > 0 && area < 640u * 400u / 4, "count change damaged %llu pixels",
          (unsigned long long)area);
    check_incremental(ui, &inc, "count 1");

    /* disabled: no message; press here, release elsewhere: no message */
    kui_id off = find_by_name(ui, "button", "Off");
    click(ui, rect_of(ui, off));
    CHECK(!kui_message(ui, &m), "a disabled button sent a message");
    kui_id save = find_by_name(ui, "button", "Save");
    struct gfx_rect sr = rect_of(ui, save);
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 1,
                           .x = sr.x + 2, .y = sr.y + 2 };
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_UP;
    e.x = 2;
    e.y = 300;
    kui_event(ui, &e);
    CHECK(!kui_message(ui, &m), "a press released elsewhere sent a message");
    check_incremental(ui, &inc, "after a cancelled press");

    /* Tab order follows the tree; Enter presses; Shift+Tab goes back */
    kui_id order[8] = { 0 };
    for (int i = 0; i < 8; i++) {
        CHECK(key(ui, KUI_KEY_TAB, 0) & KUI_HANDLED, "Tab not handled");
        order[i] = kui_focused(ui);
    }
    kui_id reset = find_by_name(ui, "button", "Reset");
    kui_id cancel = find_by_name(ui, "button", "Cancel");
    kui_id del = find_by_name(ui, "button", "Delete");
    kui_id canvas = find_by_name(ui, "custom", "Bar chart");
    /* Save was focused by the cancelled press: Tab goes on from it */
    CHECK(order[0] == cancel && order[1] == del && order[2] == canvas && order[3] == add &&
          order[4] == reset && order[5] == save, "Tab order wrong");
    check_incremental(ui, &inc, "after Tab");
    while (kui_focused(ui) != del)
        key(ui, KUI_KEY_TAB, 0);
    key(ui, KUI_KEY_TAB, KUI_MOD_SHIFT);
    CHECK(kui_focused(ui) == cancel, "Shift+Tab did not go back");
    CHECK(key(ui, KUI_KEY_ENTER, 0) & KUI_MESSAGE, "Enter did not press");
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_RESET && m.source == KUI_SOURCE_PERSON,
          "Enter: wrong message");
    check_incremental(ui, &inc, "after Enter");

    /* the wheel scrolls the list, within its ends */
    kui_id list = 0;
    struct gfx_rect lr = { 0 };
    {
        static char text[1 << 16];
        kui_meaning(ui, text, sizeof text);
        char *s = strstr(text, "scroll id=");
        CHECK(s != NULL, "no scroll area in the meaning tree");
        if (s != NULL) {
            list = (kui_id)strtoull(s + 10, NULL, 16);
            lr = rect_of(ui, list);
        }
    }
    kui_id row0 = kui_child_id(list, kui_key_n("row", 0));
    int32_t y0 = rect_of(ui, row0).y;
    e = (struct kui_event){ .size = sizeof e, .kind = KUI_EV_WHEEL, .x = lr.x + 10,
                            .y = lr.y + 10, .delta = 1 };
    CHECK(kui_event(ui, &e) & KUI_REDRAW, "the wheel did not scroll");
    CHECK(rect_of(ui, row0).y == y0 - 48, "scrolled by %d", (int)(y0 - rect_of(ui, row0).y));
    check_incremental(ui, &inc, "after the wheel");
    e.delta = 100;
    kui_event(ui, &e);
    kui_id last = kui_child_id(list, kui_key_n("row", 29));
    struct gfx_rect lastr = rect_of(ui, last);
    CHECK(lastr.y + lastr.h == lr.y + lr.h - 4, "the end: last row " RECT_FMT " list " RECT_FMT,
          RECT_ARGS(lastr), RECT_ARGS(lr));
    check_incremental(ui, &inc, "at the end");
    /* the scroll position survives a rebuild */
    CHECK(frame(ui, 640, 400) == 0, "sample refused");
    CHECK(rect_of(ui, last).y == lastr.y, "the scroll position was lost");
    CHECK(damage_area(ui) == 0, "a rebuild after scrolling damaged %llu",
          (unsigned long long)damage_area(ui));
    /* fewer rows: the position is clamped to the new end */
    state.rows = 5;
    CHECK(frame(ui, 640, 400) == 0, "sample refused");
    CHECK(rect_of(ui, row0).y == y0, "not back at the top: %d vs %d", (int)rect_of(ui, row0).y,
          (int)y0);
    check_incremental(ui, &inc, "fewer rows");

    /* a longer paragraph: the card grows, the layout below moves */
    state.long_text = true;
    CHECK(frame(ui, 640, 400) == 0, "sample refused");
    check_incremental(ui, &inc, "long text");

    kui_destroy(ui);
    free(inc.pixels);
}

/* ------------------------------------------------------------- actions -- */

static void test_actions(void)
{
    kui_ui *ui = new_ui();
    state = (struct sample){ .count = 1, .rows = 3 };
    CHECK(frame(ui, 640, 400) == 0, "sample refused");
    kui_id save = find_by_name(ui, "button", "Save");
    kui_id off = find_by_name(ui, "button", "Off");
    kui_id canvas = find_by_name(ui, "custom", "Bar chart");
    struct kui_msg m;
    CHECK(kui_act(ui, save, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == 0, "agent press refused");
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_SAVE && m.source == KUI_SOURCE_AGENT &&
          m.agent == 7, "agent press: wrong message");
    CHECK(kui_act(ui, save, KUI_ACT_PRESS, KUI_SOURCE_PROGRAM, 7) == 0, "program press");
    CHECK(kui_message(ui, &m) && m.source == KUI_SOURCE_PROGRAM && m.agent == 0,
          "a program's message carries an agent");
    CHECK(kui_act(ui, off, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EPERM, "disabled pressed");
    CHECK(kui_act(ui, 12345, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -ENOENT, "no such element");
    CHECK(kui_act(ui, save, 99, KUI_SOURCE_AGENT, 7) == -ENOSYS, "no such action");
    CHECK(kui_act(ui, save, KUI_ACT_PRESS, 9, 7) == -EINVAL, "bad source");
    kui_id title = find_by_name(ui, "text", "Clicks: 1");
    CHECK(title != 0 && kui_act(ui, title, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -ENOSYS,
          "a text was pressed");
    CHECK(kui_act(ui, canvas, KUI_ACT_FOCUS, KUI_SOURCE_AGENT, 7) == 0 &&
          kui_focused(ui) == canvas, "focus by action");
    /* a full queue refuses, and says so */
    int queued = 0;
    while (kui_act(ui, save, KUI_ACT_PRESS, KUI_SOURCE_PROGRAM, 0) == 0)
        queued++;
    CHECK(queued == KUI_MAX_MESSAGES, "queued %d", queued);
    CHECK(kui_act(ui, save, KUI_ACT_PRESS, KUI_SOURCE_PROGRAM, 0) == -ENOSPC, "full queue");
    CHECK(kui_messages_lost(ui) == 2, "lost %llu", (unsigned long long)kui_messages_lost(ui));
    while (kui_message(ui, &m))
        ;
    kui_destroy(ui);
}

/* -------------------------------------------------------------- limits -- */

static void test_limits(void)
{
    kui_ui *ui = NULL;
    struct kui_config c = { .size = sizeof c, .max_elements = 10, .text_bytes = 32 };
    CHECK(kui_create(&c, &ui) == 0, "small config refused");
    kui_begin(ui, 100, 100);
    kui_column(ui) {
        for (int i = 0; i < 20; i++)
            kui_text(ui, "x", KUI_KEY_N("t", (uint64_t)i));
    }
    CHECK(kui_end(ui) == -E2BIG, "too many elements not reported");
    CHECK(kui_element_count(ui) == 10, "kept %u", kui_element_count(ui));

    kui_begin(ui, 100, 100);
    kui_text(ui, "0123456789012345678901234567890123456789");
    CHECK(kui_end(ui) == -ENOSPC, "text space not reported");
    kui_destroy(ui);

    ui = new_ui();
    kui_begin(ui, 100, 100);
    for (int i = 0; i < KUI_MAX_DEPTH + 10; i++)
        kui_open(ui, KUI_COLUMN, NULL);
    kui_text(ui, "deep");
    for (int i = 0; i < KUI_MAX_DEPTH + 10; i++)
        kui_close(ui);
    CHECK(kui_end(ui) == -E2BIG, "too deep not reported");
    CHECK(kui_element_count(ui) == KUI_MAX_DEPTH + 1, "deep: %u", kui_element_count(ui));

    kui_begin(ui, 100, 100);
    kui_close(ui);
    CHECK(kui_end(ui) == -EINVAL, "a close without an open");
    kui_begin(ui, 100, 100);
    kui_open(ui, KUI_ROW, NULL);
    CHECK(kui_end(ui) == -EINVAL, "an open without a close");
    kui_begin(ui, 100, 100);
    kui_open(ui, KUI_TEXT, NULL);
    kui_close(ui);
    CHECK(kui_end(ui) == -EINVAL, "a leaf opened as a container");
    CHECK(kui_end(ui) == -EINVAL, "kui_end twice");
    kui_text(ui, "after the end");
    kui_begin(ui, -5, 1 << 30);           /* clamped */
    CHECK(kui_end(ui) == 0, "an empty frame refused");

    struct kui_props tiny = { .size = 4, .flags = KUI_DISABLED };
    kui_begin(ui, 100, 100);
    kui_button_z(ui, &tiny, "old program");   /* a smaller struct: defaults */
    CHECK(kui_end(ui) == 0, "a short props struct refused");

    struct kui_config bad = { .size = sizeof bad, .max_elements = KUI_MAX_ELEMENTS + 1 };
    kui_ui *none = NULL;
    CHECK(kui_create(&bad, &none) == -EINVAL && none == NULL, "a huge config accepted");
    bad = (struct kui_config){ .size = 3 };
    CHECK(kui_create(&bad, &none) == -EINVAL, "a short config accepted");
    CHECK(kui_create(NULL, NULL) == -EINVAL, "NULL out accepted");
    kui_destroy(ui);
    kui_destroy(NULL);
}

/* ------------------------------------------------------------ meaning -- */

static void test_meaning(void)
{
    kui_ui *ui = new_ui();
    kui_begin(ui, 200, 100);
    kui_column(ui, KUI_KEY("c"), .pad = KUI_EDGES(4)) {
        kui_text(ui, "say \"hi\"\n\\", KUI_KEY("t"));
        kui_button(ui, "Go", KUI_KEY("go"), .msg = 1);
        kui_button(ui, "No", KUI_KEY("no"), .msg = 2, .flags = KUI_DISABLED);
    }
    CHECK(kui_end(ui) == 0, "meaning frame refused");
    char text[2048];
    size_t n = kui_meaning(ui, text, sizeof text);
    CHECK(n == strlen(text), "length %zu vs %zu", n, strlen(text));
    kui_id c = kui_child_id(root_id(), kui_key("c"));
    char expect[2048];
    struct gfx_rect t = rect_of(ui, kui_child_id(c, kui_key("t")));
    struct gfx_rect go = rect_of(ui, kui_child_id(c, kui_key("go")));
    struct gfx_rect no = rect_of(ui, kui_child_id(c, kui_key("no")));
    struct gfx_rect cr = rect_of(ui, c);
    snprintf(expect, sizeof expect,
             "kui-meaning 1 elements=5 width=200 height=100 scale=100 agents=on\n"
             "group id=%016llx at=0,0,200,100\n"
             "  group id=%016llx at=" RECT_FMT "\n"
             "    text id=%016llx name=\"say \\\"hi\\\"\\x0a\\\\\" at=" RECT_FMT "\n"
             "    button id=%016llx name=\"Go\" actions=press,focus at=" RECT_FMT "\n"
             "    button id=%016llx name=\"No\" state=disabled at=" RECT_FMT "\n",
             (unsigned long long)root_id(), (unsigned long long)c, RECT_ARGS(cr),
             (unsigned long long)kui_child_id(c, kui_key("t")), RECT_ARGS(t),
             (unsigned long long)kui_child_id(c, kui_key("go")), RECT_ARGS(go),
             (unsigned long long)kui_child_id(c, kui_key("no")), RECT_ARGS(no));
    CHECK(strcmp(text, expect) == 0, "meaning:\n%s\nexpected:\n%s", text, expect);
    /* like snprintf: cut, terminated, full length returned */
    char small[16];
    CHECK(kui_meaning(ui, small, sizeof small) == n && strlen(small) == 15 &&
          memcmp(small, text, 15) == 0, "a short buffer");
    CHECK(kui_meaning(ui, NULL, 0) == n, "a NULL buffer");
    kui_destroy(ui);

    /* K778: outside text (a Wi-Fi name) can hide or reorder what is read.
     * Bidirectional and invisible characters and C1 controls show as
     * \uXXXX, a byte that isn't UTF-8 as \xNN; a real U+FFFD, accents
     * and other scripts stay as they are. */
    ui = new_ui();
    kui_begin(ui, 200, 100);
    kui_text(ui, "a\xE2\x80\xAE" "b\xE2\x80\x8B" "c\xFF" "d\xC2\x85" "e\xC3\xA9"
                 "\xEF\xBF\xBD" "\xE2\x81\xA6" "f\xEF\xBB\xBF" "\xE2\x82" "g\xD0\x96",
             KUI_KEY("t"));
    CHECK(kui_end(ui) == 0, "meaning frame refused");
    n = kui_meaning(ui, text, sizeof text);
    const char *want = "name=\"a\\u202eb\\u200bc\\xffd\\u0085e\xC3\xA9\xEF\xBF\xBD\\u2066"
                       "f\\ufeff\\xe2\\x82g\xD0\x96\"";
    CHECK(strstr(text, want) != NULL, "hidden characters:\n%s\nwanted %s", text, want);
    kui_destroy(ui);
}

/* -------------------------------------------------------------- golden -- */

/* The sample window's reference pictures (kuitest_sample.h holds the
 * hashes, shared with the Kovalen program kuitest). Painting is also
 * checked to give the same pixels in steps as at once. */
static void test_golden(const struct kui_theme *dark, const struct kui_theme *light)
{
    for (size_t g = 0; g < SAMPLE_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_goldens[g];
        kui_ui *ui = new_ui();
        int32_t w, h;
        CHECK(sample_golden_scene(ui, &state, gold->light ? light : dark, gold->scale, &w,
                                  &h) == 0, "the golden scene failed");
        struct canvas c;
        canvas_init(&c, w, h);
        kui_paint(ui, &c.s, true);
        canvas_write(&c, gold->name);
        uint64_t got = canvas_hash(&c);
        CHECK(got == gold->hash, "golden %s: 0x%016llx, expected 0x%016llx", gold->name,
              (unsigned long long)got, (unsigned long long)gold->hash);
        free(c.pixels);
        kui_destroy(ui);
    }
}

/* TK9: every sample scene in "High contrast black" (kuitest draws the
 * same on Kovalen). */
static void test_contrast_goldens(void)
{
    struct gfx_surface picture;
    sample_picture(&picture);
    for (size_t g = 0; g < SAMPLE_CONTRAST_GOLDENS; g++) {
        const struct sample_contrast_golden *gold = &sample_contrast_goldens[g];
        kui_ui *ui = new_ui();
        int32_t w = 0, h = 0;
        CHECK(sample_contrast_scene(ui, &state, gold, &picture, &w, &h) == 0,
              "the high-contrast scene %s failed", gold->name);
        struct canvas c;
        canvas_init(&c, w, h);
        kui_paint(ui, &c.s, true);
        canvas_write(&c, gold->name);
        uint64_t got = canvas_hash(&c);
        CHECK(got == gold->hash, "golden %s: 0x%016llx, expected 0x%016llx", gold->name,
              (unsigned long long)got, (unsigned long long)gold->hash);
        free(c.pixels);
        kui_destroy(ui);
    }
}

/* ----------------------------------------------- controls and styles -- */

const char *kui__template_check(const struct kui_template *t);

/* The colour at the middle of an element's rectangle, after painting. */
static uint32_t pixel_at(struct canvas *c, struct gfx_rect r, int32_t dx, int32_t dy)
{
    return c->pixels[(r.y + dy) * c->s.width + r.x + dx];
}

static void test_controls(const struct kui_theme *dark, const struct kui_theme *light)
{
    /* every built-in template is well formed */
    static const enum kui_kind kinds[] = { KUI_BUTTON, KUI_CHECKBOX, KUI_SWITCH, KUI_RADIO,
                                           KUI_LINK, KUI_BADGE, KUI_PROGRESS, KUI_SLIDER,
                                           KUI_SEGMENT, KUI_SPINNER };
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++)
        for (uint8_t v = 0; v < 6; v++) {
            const struct kui_template *t = kui_template_builtin(kinds[k], v);
            const char *problem = kui__template_check(t);
            CHECK(t != NULL && problem == NULL, "built-in template %d/%d: %s", (int)kinds[k],
                  (int)v, problem != NULL ? problem : "missing");
        }
    CHECK(kui_template_builtin(KUI_TEXT, 0) == NULL, "text has a template");

    /* the goldens, with painting in steps checked too */
    for (size_t g = 0; g < SAMPLE_CONTROL_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_control_goldens[g];
        kui_ui *ui = new_ui();
        int32_t w, h;
        CHECK(sample_controls_scene(ui, gold->light ? light : dark, gold->scale, &w, &h) == 0,
              "the controls scene failed");
        struct canvas c;
        canvas_init(&c, w, h);
        kui_paint(ui, &c.s, true);
        canvas_write(&c, gold->name);
        uint64_t got = canvas_hash(&c);
        CHECK(got == gold->hash, "golden %s: 0x%016llx, expected 0x%016llx", gold->name,
              (unsigned long long)got, (unsigned long long)gold->hash);
        free(c.pixels);
        kui_destroy(ui);
    }

    /* behaviour: clicks send the new value; disabled ones send nothing */
    kui_ui *ui = new_ui();
    uint32_t round = 0;
    CHECK(sample_controls_setup(ui, &round) == 0 && round == 1, "setup");
    struct canvas inc;
    canvas_init(&inc, 520, 300);
    kui_begin(ui, 520, 300);
    sample_controls_view(ui, round);
    CHECK(kui_end(ui) == 0, "controls frame refused");
    check_incremental(ui, &inc, "controls");
    struct kui_msg m;
    click(ui, rect_of(ui, sample_control_id("checks", "c-off")));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_TOGGLE && m.value == 1, "check box: on");
    click(ui, rect_of(ui, sample_control_id("checks", "c-on")));
    CHECK(kui_message(ui, &m) && m.value == 0, "check box: off");
    click(ui, rect_of(ui, sample_control_id("checks", "c-dis")));
    CHECK(!kui_message(ui, &m), "a disabled check box sent a message");
    click(ui, rect_of(ui, sample_control_id("radios", "r-small")));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_PICK && m.value == 1, "radio");
    click(ui, rect_of(ui, sample_control_id("switches", "s-wifi")));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_WIFI && m.value == 0, "switch: off");
    check_incremental(ui, &inc, "after clicks");
    /* the keyboard: Space toggles the focused one; an agent can press */
    kui_id bt = sample_control_id("switches", "s-bt");
    CHECK(kui_act(ui, bt, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus Bluetooth");
    CHECK(key(ui, KUI_KEY_SPACE, 0) & KUI_MESSAGE, "Space did nothing");
    CHECK(kui_message(ui, &m) && m.value == 1 && m.element == bt, "Space: wrong message");
    CHECK(kui_act(ui, bt, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == 0 && kui_message(ui, &m) &&
          m.source == KUI_SOURCE_AGENT && m.value == 1, "an agent's toggle");
    CHECK(kui_act(ui, sample_control_id("switches", "s-dis"), KUI_ACT_PRESS, KUI_SOURCE_AGENT,
                  3) == -EPERM, "a disabled switch was toggled");
    check_incremental(ui, &inc, "after keys");
    /* a line of text may draw its letters' soft edges past its box: a new
     * one must damage that margin too (the fuzzer found it missing) */
    {
        kui_ui *t = new_ui();
        struct canvas tc;
        canvas_init(&tc, 96, 64);
        kui_begin(t, 96, 64);
        CHECK(kui_end(t) == 0, "empty frame");
        check_incremental(t, &tc, "empty");
        kui_begin(t, 96, 64);
        kui_radio(t, "Radio", .flags = KUI_DISABLED);
        CHECK(kui_end(t) == 0, "radio frame");
        check_incremental(t, &tc, "a new radio's label edge");
        /* every font, a few words, each shown and then taken away */
        static const char *const words[] = { "Radio", "Reset", "Secondary text", "Wi-Fi",
                                             "Off", "named", "Clicks: 3" };
        for (int f = 0; f < KUI_FONT_COUNT; f++)
            for (size_t w = 0; w < sizeof words / sizeof words[0]; w++) {
                kui_begin(t, 96, 64);
                kui_text(t, words[w], .font = KUI_FONT(f));
                CHECK(kui_end(t) == 0, "text frame");
                check_incremental(t, &tc, "a fit-sized text shown");
                kui_begin(t, 96, 64);
                CHECK(kui_end(t) == 0, "empty frame");
                check_incremental(t, &tc, "a fit-sized text taken away");
            }
        /* a scroll bar stays in its scroller, however narrow: only the
         * scroller comes and goes (its parent stays the same), so only its
         * own area is redrawn when it goes */
        for (int round = 0; round < 3; round++) {
            kui_begin(t, 96, 64);
            kui_row(t, KUI_KEY("keep"), .width = KUI_FIXED(60), .height = KUI_FIXED(4),
                    .pad = { .left = 30 })
                if (round == 1)
                    kui_scroll(t, KUI_KEY("narrow"), .width = KUI_FIXED(2),
                               .height = KUI_FIXED(50))
                        kui_box(t, .width = KUI_FIXED(2), .height = KUI_FIXED(300));
            CHECK(kui_end(t) == 0, "narrow scroller frame");
            check_incremental(t, &tc, "a narrow scroller, then without it");
        }
        /* a mark stays in its box, so taking it away leaves nothing */
        kui_begin(t, 96, 64);
        kui_mark(t, .width = KUI_FIXED(74), .height = KUI_FIXED(2), .mark = KUI_MARK_CHECK);
        CHECK(kui_end(t) == 0, "mark frame");
        check_incremental(t, &tc, "a check in a thin box");
        kui_begin(t, 96, 64);
        CHECK(kui_end(t) == 0, "empty frame");
        check_incremental(t, &tc, "the thin check taken away");
        free(tc.pixels);
        kui_destroy(t);
    }
    /* the meaning tree lists controls, not their parts */
    static char text[8192];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "checkbox id=") && strstr(text, "name=\"On\" state=checked") &&
          strstr(text, "switch id=") && strstr(text, "radio id=") &&
          strstr(text, "button id=") && strstr(text, "name=\"Agree\"") &&
          !strstr(text, "decoration"), "meaning:\n%s", text);

    /* the program's style reaches the bound part only: the pill's face is
     * the network colour, its label stays where the template puts it */
    struct gfx_rect pill = rect_of(ui, sample_control_id("styled", "pill"));
    CHECK(pixel_at(&inc, pill, 3, pill.h / 2) == dark->color[KUI_C_RESOURCE_NETWORK],
          "the pill class's face: %08x", pixel_at(&inc, pill, 3, pill.h / 2));
    /* hover: the class's hover face */
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE, .x = pill.x + 3,
                           .y = pill.y + pill.h / 2 };
    kui_event(ui, &e);
    check_incremental(ui, &inc, "after hover over the pill");
    CHECK(pixel_at(&inc, pill, 3, pill.h / 2) == dark->color[KUI_C_GOOD], "the pill on hover");
    free(inc.pixels);
    kui_destroy(ui);
}

static void test_widgets(const struct kui_theme *dark, const struct kui_theme *light)
{
    struct gfx_surface picture;
    sample_picture(&picture);
    for (size_t g = 0; g < SAMPLE_WIDGET_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_widget_goldens[g];
        kui_ui *ui = new_ui();
        int32_t w, h;
        CHECK(sample_widgets_scene(ui, gold->light ? light : dark, gold->scale, &picture, &w,
                                   &h) == 0, "the widgets scene failed");
        struct canvas c;
        canvas_init(&c, w, h);
        kui_paint(ui, &c.s, true);
        canvas_write(&c, gold->name);
        uint64_t got = canvas_hash(&c);
        CHECK(got == gold->hash, "golden %s: 0x%016llx, expected 0x%016llx", gold->name,
              (unsigned long long)got, (unsigned long long)gold->hash);
        free(c.pixels);
        kui_destroy(ui);
    }

    kui_ui *ui = new_ui();
    struct canvas inc;
    canvas_init(&inc, 520, 400);
    kui_begin(ui, 520, 400);
    sample_widgets_view(ui, &picture);
    CHECK(kui_end(ui) == 0, "widgets frame refused");
    check_incremental(ui, &inc, "widgets");
    struct kui_msg m;
    /* the progress bar's fill follows the value: 40% of 300 points */
    kui_id p40 = sample_widget_id("bars", "p40");
    struct gfx_rect bar = rect_of(ui, p40);
    CHECK(bar.w == 300, "progress width %d", (int)bar.w);
    /* every variant keeps its own template (variants above 3 were once
     * reset to the default): the question badge is round, the icon
     * button square */
    struct gfx_rect bq = rect_of(ui, sample_widget_id("marks", "bq"));
    struct gfx_rect ic = rect_of(ui, sample_widget_id("tools", "i-close"));
    CHECK(bq.w == 20 && bq.h == 20, "question badge " RECT_FMT, RECT_ARGS(bq));
    CHECK(ic.w == 30 && ic.h == 30, "icon button " RECT_FMT, RECT_ARGS(ic));
    /* the slider: a press at its middle sends 50 (step 5), dragging sends
     * the values it passes, keys step, an agent sets */
    kui_id sl = sample_widget_id("bars", "slider");
    struct gfx_rect r = rect_of(ui, sl);
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 1,
                           .x = r.x + r.w / 2, .y = r.y + r.h / 2 };
    kui_event(ui, &e);
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_SLIDE && m.value == 50, "press: %lld",
          (long long)m.value);
    e.kind = KUI_EV_POINTER_MOVE;
    e.x = r.x + r.w + 40;               /* past the end: the most */
    kui_event(ui, &e);
    CHECK(kui_message(ui, &m) && m.value == 100, "drag past the end: %lld", (long long)m.value);
    kui_event(ui, &e);
    CHECK(!kui_message(ui, &m), "the same value sent twice");
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    CHECK(!kui_message(ui, &m), "a release sent a message");
    CHECK(kui_focused(ui) == sl, "the slider didn't take the focus");
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE) && kui_message(ui, &m) && m.value == 35,
          "Right: %lld", (long long)m.value);
    CHECK((key(ui, KUI_KEY_END, 0) & KUI_MESSAGE) && kui_message(ui, &m) && m.value == 100,
          "End");
    CHECK(kui_act_value(ui, sl, 62, KUI_SOURCE_AGENT, 4) == 0 && kui_message(ui, &m) &&
          m.value == 60 && m.source == KUI_SOURCE_AGENT, "an agent's value: %lld",
          (long long)m.value);
    CHECK(kui_act_value(ui, sl, 1ll << 40, KUI_SOURCE_AGENT, 4) == -ERANGE, "a huge value");
    CHECK(kui_act_value(ui, sample_widget_id("bars", "slider-off"), 10, KUI_SOURCE_AGENT, 4) ==
          -EPERM, "a disabled slider set");
    CHECK(kui_act_value(ui, p40, 10, KUI_SOURCE_AGENT, 4) == -ENOSYS, "a progress bar set");
    CHECK(kui_act(ui, sl, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 4) == -ENOSYS, "a slider pressed");
    check_incremental(ui, &inc, "after the slider");
    /* segments: arrows move and choose */
    kui_id day = sample_widget_id("widgets", "views");
    (void)day;
    kui_id week = kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                            kui_key("widgets")), kui_key("views"));
    week = kui_child_id(week, kui_key("week"));
    CHECK(kui_act(ui, week, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus Week");
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.msg == SAMPLE_VIEW && m.value == 1, "Right on a segment");
    kui_id month = kui_child_id(kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                                          kui_key("widgets")), kui_key("views")),
                                kui_key("month"));
    CHECK(kui_focused(ui) == month && m.element == month, "Right didn't reach Month");
    CHECK(!(key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE), "Right past the last segment");
    check_incremental(ui, &inc, "after the segments");
    /* the link and the icon button press; badges and bars take nothing */
    click(ui, rect_of(ui, sample_widget_id("marks", "link")));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_LINK, "the link");
    click(ui, rect_of(ui, sample_widget_id("tools", "i-close")));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_ICON, "the icon button");
    click(ui, rect_of(ui, sample_widget_id("marks", "b3")));
    click(ui, bar);
    CHECK(!kui_message(ui, &m), "a badge or a bar sent a message");
    check_incremental(ui, &inc, "after clicks");
    static char text[16384];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "slider id=") && strstr(text, "name=\"Volume\" actions=set,focus") &&
          strstr(text, "value=30/0-100") &&
          strstr(text, "progress id=") && strstr(text, "value=95/0-100") &&
          strstr(text, "badge id=") && strstr(text, "name=\"Warning\"") &&
          strstr(text, "segment id=") && strstr(text, "busy id=") &&
          strstr(text, "image id=") && strstr(text, "link id=") &&
          strstr(text, "name=\"Close\" actions=press,focus"), "meaning:\n%s", text);
    /* the image's version: a new version redraws it, the same doesn't */
    kui_begin(ui, 520, 400);
    sample_widgets_view(ui, &picture);
    CHECK(kui_end(ui) == 0 && damage_area(ui) == 0, "an unchanged frame damaged %llu",
          (unsigned long long)damage_area(ui));
    free(inc.pixels);
    kui_destroy(ui);
}

/* A clipboard of the test's own. */
static char clip[256];
static size_t clip_len;
static int clip_puts;

static long clip_get(void *user, char *buffer, size_t size)
{
    (void)user;
    size_t n = clip_len < size ? clip_len : size;
    memcpy(buffer, clip, n);
    return (long)n;
}

static int clip_put(void *user, const char *text, size_t length)
{
    (void)user;
    clip_puts++;
    clip_len = length < sizeof clip ? length : sizeof clip;
    memcpy(clip, text, clip_len);
    return 0;
}

static uint32_t type(kui_ui *ui, const char *text)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)strlen(text) };
    return kui_event(ui, &e);
}

/* The newest message's text, if it is a text message for `id`. */
static bool text_msg(kui_ui *ui, kui_id id, const char *want, int64_t value)
{
    struct kui_msg m, last = { 0 };
    bool any = false;
    while (kui_message(ui, &m)) {
        last = m;
        any = true;
    }
    if (!any || last.element != id || last.value != value || last.text_len != strlen(want) ||
        memcmp(last.text, want, last.text_len) != 0) {
        fprintf(stderr, "  got: %s \"%.*s\" value %lld\n", any ? "a message" : "nothing",
                (int)last.text_len, last.text != NULL ? last.text : "", (long long)last.value);
        return false;
    }
    return true;
}

static void test_text(const struct kui_theme *dark, const struct kui_theme *light)
{
    for (size_t g = 0; g < SAMPLE_TEXT_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_text_goldens[g];
        kui_ui *ui = new_ui();
        int32_t w, h;
        CHECK(sample_text_scene(ui, gold->light ? light : dark, gold->scale, &w, &h) == 0,
              "the text scene failed");
        struct canvas c;
        canvas_init(&c, w, h);
        kui_paint(ui, &c.s, true);
        canvas_write(&c, gold->name);
        uint64_t got = canvas_hash(&c);
        CHECK(got == gold->hash, "golden %s: 0x%016llx, expected 0x%016llx", gold->name,
              (unsigned long long)got, (unsigned long long)gold->hash);
        free(c.pixels);
        kui_destroy(ui);
    }

    kui_ui *ui = new_ui();
    struct kui_clipboard cb = { .size = sizeof cb, .get = clip_get, .put = clip_put };
    kui_set_clipboard(ui, &cb);
    struct sample_text t = sample_text_start;
    struct canvas inc;
    canvas_init(&inc, 440, 340);
#define FRAME() do { kui_begin(ui, 440, 340); sample_text_view(ui, &t); \
                     CHECK(kui_end(ui) == 0, "text frame"); } while (0)
    FRAME();
    check_incremental(ui, &inc, "text");
    kui_id name = sample_text_id("name");
    struct kui_msg m;

    /* typing at the end; the program's text is behind until it takes the
     * messages - and the toolkit's copy holds meanwhile */
    CHECK(kui_act(ui, name, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus name");
    key(ui, KUI_KEY_END, 0);
    CHECK(type(ui, "!") & KUI_MESSAGE, "typing sent nothing");
    FRAME();                            /* the program hasn't caught up */
    static char text[16384];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "text=\"Ada Lovelace!\""), "the typed text was lost:\n%s", text);
    CHECK(text_msg(ui, name, "Ada Lovelace!", KUI_EDIT_CHANGED), "typed: wrong message");
    FRAME();                            /* taken, and the program kept its text: it wins */
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "text=\"Ada Lovelace\""), "the program's text didn't win:\n%s", text);
    check_incremental(ui, &inc, "after typing");

    /* editing keys: select three back, type over them, Backspace */
    key(ui, KUI_KEY_END, 0);
    for (int i = 0; i < 3; i++)
        key(ui, KUI_KEY_LEFT, KUI_MOD_SHIFT);
    type(ui, "Y");
    CHECK(text_msg(ui, name, "Ada LovelY", KUI_EDIT_CHANGED), "typing over a selection");
    key(ui, KUI_KEY_BACKSPACE, 0);
    CHECK(text_msg(ui, name, "Ada Lovel", KUI_EDIT_CHANGED), "Backspace");
    key(ui, KUI_KEY_HOME, 0);
    key(ui, KUI_KEY_DELETE, 0);
    CHECK(text_msg(ui, name, "da Lovel", KUI_EDIT_CHANGED), "Home, Delete");
    type(ui, "\xC3\xA9");               /* a two-byte character, then back over it */
    key(ui, KUI_KEY_BACKSPACE, 0);
    CHECK(text_msg(ui, name, "da Lovel", KUI_EDIT_CHANGED), "a two-byte character");
    type(ui, "\x01\x7F\xFF");           /* controls and a broken byte: nothing */
    CHECK(!kui_message(ui, &m), "control characters were typed");
    /* the Space key types a space in a text box (the platform sends it as
     * a key, never as text); with Ctrl or Alt it types nothing */
    key(ui, KUI_KEY_END, 0);
    key(ui, KUI_KEY_SPACE, 0);
    CHECK(text_msg(ui, name, "da Lovel ", KUI_EDIT_CHANGED), "Space didn't type a space");
    key(ui, KUI_KEY_SPACE, KUI_MOD_SHIFT);
    CHECK(text_msg(ui, name, "da Lovel  ", KUI_EDIT_CHANGED), "Shift+Space");
    key(ui, KUI_KEY_SPACE, KUI_MOD_CTRL);
    key(ui, KUI_KEY_SPACE, KUI_MOD_ALT);
    CHECK(!kui_message(ui, &m), "Ctrl or Alt with Space typed");
    key(ui, KUI_KEY_BACKSPACE, 0);
    key(ui, KUI_KEY_BACKSPACE, 0);
    CHECK(text_msg(ui, name, "da Lovel", KUI_EDIT_CHANGED), "the spaces back off");
    /* the clipboard: copy all, paste twice; a pasted second line is left out */
    key(ui, 'a', KUI_MOD_CTRL);
    key(ui, 'c', KUI_MOD_CTRL);
    CHECK(clip_len == 8 && memcmp(clip, "da Lovel", 8) == 0, "Ctrl+C");
    key(ui, KUI_KEY_END, 0);
    key(ui, 'v', KUI_MOD_CTRL);
    CHECK(text_msg(ui, name, "da Lovelda Lovel", KUI_EDIT_CHANGED), "Ctrl+V");
    while (kui_message(ui, &m))
        ;
    memcpy(clip, "one\ntwo", 7);
    clip_len = 7;
    key(ui, 'a', KUI_MOD_CTRL);
    key(ui, 'v', KUI_MOD_CTRL);
    CHECK(text_msg(ui, name, "one", KUI_EDIT_CHANGED), "a two-line paste into one line");
    /* the limit (40 bytes) */
    type(ui, "0123456789012345678901234567890123456789XYZ");
    CHECK(text_msg(ui, name, "one0123456789012345678901234567890123456",
                   KUI_EDIT_CHANGED), "max_length");
    /* Enter submits */
    key(ui, KUI_KEY_ENTER, 0);
    CHECK(text_msg(ui, name, "one0123456789012345678901234567890123456", KUI_EDIT_SUBMIT),
          "Enter");
    t.name = "Ada";                     /* the program clears it */
    FRAME();
    check_incremental(ui, &inc, "after editing");

    /* a message waiting while the text grows (and its buffer moves) still
     * reads the text safely when taken - the newest text */
    kui_act(ui, sample_text_id("notes"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key(ui, 'a', KUI_MOD_CTRL);
    type(ui, "a");
    for (int i = 0; i < 40; i++)        /* past the first buffers' sizes */
        type(ui, "0123456789");
    CHECK(kui_message(ui, &m) && m.text_len == 401 && m.text[0] == 'a' && m.text[400] == '9',
          "a waiting message's text: %u bytes", (unsigned)m.text_len);
    while (kui_message(ui, &m))
        ;
    t.notes = "a";
    FRAME();
    t.notes = sample_text_start.notes;  /* back, for the text area's tests below */
    FRAME();
    kui_act(ui, name, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);

    /* search: Esc clears */
    kui_id find = sample_text_id("find");
    kui_act(ui, find, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    type(ui, "kov");
    CHECK(text_msg(ui, find, "kov", KUI_EDIT_CHANGED), "search typing");
    key(ui, KUI_KEY_ESCAPE, 0);
    CHECK(text_msg(ui, find, "", KUI_EDIT_CHANGED), "Esc didn't clear the search");

    /* the password: dots, the eye, never copied, never in the meaning
     * tree, never typed by an agent */
    kui_id secret = sample_text_id("secret");
    kui_act(ui, secret, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    clip_puts = 0;
    key(ui, 'a', KUI_MOD_CTRL);
    key(ui, 'c', KUI_MOD_CTRL);
    key(ui, 'x', KUI_MOD_CTRL);
    CHECK(clip_puts == 0, "a password was copied");
    CHECK(!kui_message(ui, &m), "Ctrl+X cut a password");
    CHECK(kui_act_text(ui, secret, "x", 1, KUI_SOURCE_AGENT, 1) == -EPERM, "an agent typed a "
          "password");
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "password id=") && !strstr(text, "hunter2"), "a password in the "
          "meaning tree:\n%s", text);
    FRAME();
    check_incremental(ui, &inc, "the password");
    uint64_t hidden = canvas_hash(&inc);
    struct gfx_rect pw = rect_of(ui, secret);
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 1,
                           .x = pw.x + pw.w - 14, .y = pw.y + pw.h / 2 };
    kui_event(ui, &e);                  /* hold the eye */
    check_incremental(ui, &inc, "the password shown");
    CHECK(canvas_hash(&inc) != hidden, "holding the eye showed nothing");
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    check_incremental(ui, &inc, "the password hidden again");
    CHECK(canvas_hash(&inc) == hidden, "letting go didn't hide it");

    /* the spin box: keys step; typing waits for Enter; Esc undoes */
    kui_id copies = sample_text_id("copies");
    kui_act(ui, copies, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key(ui, KUI_KEY_UP, 0);
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_COPIES && m.value == 3, "Up: %lld",
          (long long)m.value);
    t.copies = 3;
    FRAME();
    key(ui, 'a', KUI_MOD_CTRL);
    type(ui, "250");
    CHECK(!kui_message(ui, &m), "typing in a spin box sent a value before Enter");
    FRAME();                            /* half-typed: kept */
    key(ui, KUI_KEY_ENTER, 0);
    CHECK(kui_message(ui, &m) && m.value == 99, "Enter: %lld (the most is 99)",
          (long long)m.value);
    t.copies = 99;
    FRAME();
    key(ui, 'a', KUI_MOD_CTRL);
    type(ui, "7");
    key(ui, KUI_KEY_ESCAPE, 0);
    CHECK(!kui_message(ui, &m), "Esc sent a value");
    key(ui, KUI_KEY_TAB, 0);            /* leaving it after Esc: nothing */
    CHECK(!kui_message(ui, &m), "leaving after Esc sent a value");
    struct gfx_rect sp = rect_of(ui, copies);
    e = (struct kui_event){ .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 1,
                            .x = sp.x + sp.w - 8, .y = sp.y + sp.h - 8 };
    kui_event(ui, &e);                  /* the lower chevron */
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    CHECK(kui_message(ui, &m) && m.value == 98, "the lower chevron: %lld", (long long)m.value);
    t.copies = 98;
    FRAME();
    check_incremental(ui, &inc, "the spin box");

    /* the text area: Enter makes lines; Up and Down move between them */
    kui_id notes = sample_text_id("notes");
    kui_act(ui, notes, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key(ui, KUI_KEY_END, KUI_MOD_CTRL);
    key(ui, KUI_KEY_ENTER, 0);
    type(ui, "Four");
    CHECK(text_msg(ui, notes, "First line\nSecond line, a little longer than the first\nThird"
                   "\nFour", KUI_EDIT_CHANGED), "a new line");
    key(ui, KUI_KEY_UP, 0);
    key(ui, KUI_KEY_UP, 0);
    type(ui, "#");
    CHECK(text_msg(ui, notes, "First line\nSeco#nd line, a little longer than the first\nThird"
                   "\nFour", KUI_EDIT_CHANGED), "Up, Up kept the column");
    for (int i = 0; i < 10; i++) {
        key(ui, KUI_KEY_END, KUI_MOD_CTRL);
        key(ui, KUI_KEY_ENTER, 0);
    }
    while (kui_message(ui, &m))
        ;
    check_incremental(ui, &inc, "the text area scrolled");

    /* agents type into text boxes, within the rules */
    CHECK(kui_act_text(ui, name, "Grace", 5, KUI_SOURCE_AGENT, 9) == 0 && kui_message(ui, &m) &&
          m.source == KUI_SOURCE_AGENT && m.agent == 9 && m.text_len == 5, "an agent typed");
    CHECK(kui_act_text(ui, name, "a\nb", 3, KUI_SOURCE_AGENT, 9) == -EINVAL, "a newline in a box");
    CHECK(kui_act_text(ui, name, "\xFF", 1, KUI_SOURCE_AGENT, 9) == -EINVAL, "broken UTF-8");
    CHECK(kui_act_text(ui, name, "0123456789012345678901234567890123456789X", 41,
                       KUI_SOURCE_AGENT, 9) == -E2BIG, "past max_length");
    CHECK(kui_act_text(ui, notes, "a\nb", 3, KUI_SOURCE_AGENT, 9) == 0, "a text area's lines");
    check_incremental(ui, &inc, "an agent's text, drawn at once");
    CHECK(kui_act_text(ui, sample_text_id("ro"), "x", 1, KUI_SOURCE_AGENT, 9) == -EPERM,
          "a disabled box typed");
    CHECK(kui_act_text(ui, copies, "5", 1, KUI_SOURCE_AGENT, 9) == -ENOSYS, "a spin box typed");
    /* K566: but set by value, as typed text with Enter is: clamped to
     * 1-99, the agent's own message, the box showing it at once */
    while (kui_message(ui, &m))
        ;
    CHECK(kui_act_value(ui, copies, 250, KUI_SOURCE_AGENT, 9) == 0 && kui_message(ui, &m) &&
          m.msg == SAMPLE_COPIES && m.value == 99 && m.source == KUI_SOURCE_AGENT &&
          m.agent == 9, "an agent's spin box value: %lld", (long long)m.value);
    check_incremental(ui, &inc, "an agent's spin box value, drawn at once");
    CHECK(kui_act_value(ui, copies, -5, KUI_SOURCE_AGENT, 9) == 0 && kui_message(ui, &m) &&
          m.value == 1, "below the least: %lld", (long long)m.value);
    CHECK(kui_act_value(ui, copies, 42, KUI_SOURCE_AGENT, 9) == 0 && kui_message(ui, &m) &&
          m.value == 42, "within: %lld", (long long)m.value);
    CHECK(kui_act_value(ui, copies, 1ll << 40, KUI_SOURCE_AGENT, 9) == -ERANGE &&
          !kui_message(ui, &m), "a huge value");
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "spinbox id=") != NULL && strstr(text, "actions=set,step") != NULL,
          "a spin box says it can be set:\n%s", text);
    CHECK(kui_act(ui, name, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 9) == -ENOSYS, "a box pressed");
    while (kui_message(ui, &m))
        ;
    /* a disabled box can't take the keyboard, so it takes no typing */
    CHECK(kui_act(ui, sample_text_id("ro"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == -EPERM,
          "a disabled box took the focus");
    click(ui, rect_of(ui, sample_text_id("ro")));
    CHECK(kui_focused(ui) != sample_text_id("ro"), "a click focused a disabled box");
    t.name = "Grace";
    t.notes = "a\nb";
    FRAME();
    check_incremental(ui, &inc, "after the agent");
#undef FRAME
    free(inc.pixels);
    kui_destroy(ui);
}

static void test_lists(const struct kui_theme *dark, const struct kui_theme *light)
{
    struct gfx_surface picture;
    sample_picture(&picture);
    for (size_t g = 0; g < SAMPLE_LIST_GOLDENS; g++) {
        const struct sample_golden *gold = &sample_list_goldens[g];
        kui_ui *ui = new_ui();
        int32_t w, h;
        CHECK(sample_lists_scene(ui, gold->light ? light : dark, gold->scale, &picture, &w,
                                 &h) == 0, "the lists scene failed");
        struct canvas c;
        canvas_init(&c, w, h);
        kui_paint(ui, &c.s, true);
        canvas_write(&c, gold->name);
        uint64_t got = canvas_hash(&c);
        CHECK(got == gold->hash, "golden %s: 0x%016llx, expected 0x%016llx", gold->name,
              (unsigned long long)got, (unsigned long long)gold->hash);
        free(c.pixels);
        kui_destroy(ui);
    }

    kui_ui *ui = new_ui();
    struct sample_lists st = sample_lists_start;
    struct canvas inc;
    canvas_init(&inc, 760, 420);
#define FRAME() do { kui_begin(ui, 760, 420); sample_lists_view(ui, &st, &picture); \
                     CHECK(kui_end(ui) == 0, "lists frame"); } while (0)
    FRAME();
    FRAME();
    check_incremental(ui, &inc, "lists");
    kui_id rows = sample_list_id("rows"), tree = sample_list_id("tree");
    kui_id grid = sample_list_id("grid"), tiles = sample_list_id("tiles");
    struct kui_msg m;
    static char text[65536];

    /* only the rows in sight are described */
    kui_meaning(ui, text, sizeof text);
    unsigned described = 0;
    for (const char *p = strstr(text, "file-"); p != NULL; p = strstr(p + 1, "file-"))
        described++;
    CHECK(described > 5 && described < 30, "%u rows described of 1000", described);
    CHECK(strstr(text, "list id=") && strstr(text, "chosen=2 count=1000 first=0") &&
          strstr(text, "state=selected") && strstr(text, "columnheader id=") &&
          strstr(text, "state=sorted-up") && strstr(text, "state=current") &&
          strstr(text, "disclosure id=") && strstr(text, "state=open"), "meaning:\n%s", text);

    /* a click chooses an item and gives its list the keys */
    struct gfx_rect r5 = rect_of(ui, kui_child_id(rows, kui_key_n("item", 5)));
    click(ui, r5);
    memset(&m, 0, sizeof m);
    bool got = kui_message(ui, &m);
    CHECK(got && m.msg == SAMPLE_PICK_ROW && m.value == 5 && m.what == KUI_WHAT_PRESS,
          "a click on row 5 " RECT_FMT ": %d msg %u value %lld what %u", RECT_ARGS(r5), got,
          m.msg, (long long)m.value, m.what);
    CHECK(kui_focused(ui) == rows, "the click didn't focus the list");
    st.row = 5;
    FRAME();
    /* keys: Down, Page Down, End (it scrolls: the frame must be described
     * again), Enter */
    CHECK((key(ui, KUI_KEY_DOWN, 0) & KUI_MESSAGE) && kui_message(ui, &m) && m.value == 6,
          "Down");
    st.row = 6;
    FRAME();
    uint32_t r = key(ui, KUI_KEY_END, 0);
    CHECK((r & KUI_REBUILD) && kui_message(ui, &m) && m.value == 999, "End: %lld",
          (long long)m.value);
    st.row = 999;
    FRAME();
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "file-1000.txt") != NULL, "the last row isn't described after End");
    CHECK((key(ui, KUI_KEY_ENTER, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.what == KUI_WHAT_ACTIVATE && m.value == 999, "Enter");
    check_incremental(ui, &inc, "the table at its end");
    /* the wheel, then the same frame described again: nothing changes */
    struct kui_event wheel = { .size = sizeof wheel, .kind = KUI_EV_WHEEL, .x = r5.x + 20,
                               .y = r5.y, .delta = -2 };
    CHECK(kui_event(ui, &wheel) & KUI_REBUILD, "the wheel didn't ask for a new frame");
    FRAME();
    check_incremental(ui, &inc, "after the wheel");
    FRAME();
    CHECK(damage_area(ui) == 0, "an unchanged list frame damaged %llu",
          (unsigned long long)damage_area(ui));
    /* headers sort; an agent chooses */
    click(ui, rect_of(ui, kui_child_id(kui_child_id(kui_child_id(kui_child_id(kui_child_id(
        kui_child_id(0, kui_key("kui-root")), kui_key("lists")), kui_key("top")),
        kui_key("table")), kui_key("heads")), kui_key("h-name"))));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_SORT && m.value == 1, "the sorted header: %lld",
          (long long)m.value);
    CHECK(kui_act_value(ui, rows, 500, KUI_SOURCE_AGENT, 3) == 0 && kui_message(ui, &m) &&
          m.value == 500 && m.source == KUI_SOURCE_AGENT, "an agent chose");
    CHECK(kui_act_value(ui, rows, 1000, KUI_SOURCE_AGENT, 3) == -ERANGE, "past the end");
    CHECK(kui_act_value(ui, rows, -1, KUI_SOURCE_AGENT, 3) == -ERANGE, "below 0");

    /* the tree: Right and Left are the program's fold; the chevron toggles */
    CHECK(kui_act(ui, tree, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus the tree");
    CHECK((key(ui, KUI_KEY_LEFT, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.what == KUI_WHAT_COLLAPSE && m.value == 1, "Left in the tree");
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.what == KUI_WHAT_EXPAND && m.value == 1, "Right in the tree");
    click(ui, rect_of(ui, kui_child_id(kui_child_id(tree, kui_key_n("item", 1)),
                                       kui_key("fold"))));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_FOLD && m.value == 0, "the chevron");
    st.open1 = false;
    FRAME();
    check_incremental(ui, &inc, "the tree folded");

    /* the data grid: a click makes a cell current */
    click(ui, rect_of(ui, kui_child_id(kui_child_id(grid, kui_key_n("item", 3)),
                                       kui_key_n("cell", 2))));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_PICK_CELL && m.value == 11, "a cell: %lld",
          (long long)m.value);
    /* tiles: Right one, Down a row of them */
    CHECK(kui_act(ui, tiles, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus the tiles");
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE) && kui_message(ui, &m) && m.value == 2,
          "Right in the tiles");
    st.tile = 2;
    FRAME();
    CHECK((key(ui, KUI_KEY_DOWN, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.value == 2 + (int64_t)((736 - 0) / 104), "Down in the tiles: %lld",
          (long long)m.value);
    while (kui_message(ui, &m))
        ;
    check_incremental(ui, &inc, "the tiles");

    /* millions of rows: the end is reachable, and only a screenful is
     * described */
    st.rows = 5000000;
    st.row = 0;
    FRAME();
    kui_act(ui, rows, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    CHECK((key(ui, KUI_KEY_END, 0) & KUI_REBUILD) && kui_message(ui, &m) && m.value == 4999999,
          "End of five million");
    st.row = 4999999;
    FRAME();
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "file-5000000.txt") != NULL, "the five millionth row isn't there");
    CHECK(kui_element_count(ui) < 600, "%u elements for five million rows",
          kui_element_count(ui));
    struct gfx_rect last = rect_of(ui, kui_child_id(rows, kui_key_n("item", 4999999)));
    struct gfx_rect lr = rect_of(ui, rows);
    CHECK(last.y + last.h == lr.y + lr.h, "the last row " RECT_FMT " list " RECT_FMT,
          RECT_ARGS(last), RECT_ARGS(lr));
    check_incremental(ui, &inc, "five million rows");
#undef FRAME
    free(inc.pixels);
    kui_destroy(ui);
}

static kui_id shell_id(const char *const *path, int n)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (int i = 0; i < n; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return id;
}
#define SHELL_ID(...) shell_id((const char *const[]){ __VA_ARGS__ }, \
                               sizeof (const char *const[]){ __VA_ARGS__ } / sizeof(char *))

static void test_shell(const struct kui_theme *dark, const struct kui_theme *light)
{
    for (size_t g = 0; g < SAMPLE_SHELL_GOLDENS; g++) {
        const struct sample_shell_golden *gold = &sample_shell_goldens[g];
        kui_ui *ui = new_ui();
        int32_t w, h;
        CHECK(sample_shell_scene(ui, gold->light ? light : dark, gold->scale, gold->state, &w,
                                 &h) == 0, "the shell scene failed");
        struct canvas c;
        canvas_init(&c, w, h);
        kui_paint(ui, &c.s, true);
        canvas_write(&c, gold->name);
        uint64_t got = canvas_hash(&c);
        CHECK(got == gold->hash, "golden %s: 0x%016llx, expected 0x%016llx", gold->name,
              (unsigned long long)got, (unsigned long long)gold->hash);
        free(c.pixels);
        kui_destroy(ui);
    }

    kui_ui *ui = new_ui();
    struct sample_shell st = sample_shell_state(0);
    st.menu = 0;
    st.recent = false;
    struct canvas inc;
    canvas_init(&inc, 640, 400);
#define FRAME() do { kui_begin(ui, 640, 400); sample_shell_view(ui, &st); \
                     CHECK(kui_end(ui) == 0, "shell frame"); } while (0)
    FRAME();
    check_incremental(ui, &inc, "shell");
    struct kui_msg m;
    kui_id file = SHELL_ID("shell", "menubar", "file");
    kui_id menu = SHELL_ID("file-menu");

    /* the menu opens under its title and takes the keyboard */
    CHECK(kui_act(ui, file, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus File");
    CHECK((key(ui, KUI_KEY_DOWN, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.msg == SAMPLE_MENU && m.value == 1, "Down on a title opens it");
    st.menu = 1;
    FRAME();
    check_incremental(ui, &inc, "the menu open");
    struct gfx_rect fr = rect_of(ui, file), mr = rect_of(ui, menu);
    CHECK(mr.x == fr.x && mr.y == fr.y + fr.h, "the menu " RECT_FMT " under File " RECT_FMT,
          RECT_ARGS(mr), RECT_ARGS(fr));
    CHECK(kui_focused(ui) == kui_child_id(menu, kui_key("m-new")), "the menu took the keys "
          "(its first item, not its ticked one)");
    {
        /* a pop-up's items go down (not all on one spot) and span it */
        struct gfx_rect a = rect_of(ui, kui_child_id(menu, kui_key("m-new")));
        struct gfx_rect b = rect_of(ui, kui_child_id(menu, kui_key("m-open")));
        struct gfx_rect c = rect_of(ui, kui_child_id(menu, kui_key("m-hidden")));
        CHECK(b.y >= a.y + a.h && c.y >= b.y + b.h, "menu items " RECT_FMT " " RECT_FMT
              " " RECT_FMT " don't go down", RECT_ARGS(a), RECT_ARGS(b), RECT_ARGS(c));
        CHECK(a.w == b.w && b.w == c.w && a.x == mr.x && a.w == mr.w,
              "menu items " RECT_FMT " don't span the menu " RECT_FMT, RECT_ARGS(a),
              RECT_ARGS(mr));
    }
    /* arrows move along the items (past the separator), Enter runs one */
    key(ui, KUI_KEY_DOWN, 0);
    key(ui, KUI_KEY_DOWN, 0);
    CHECK(kui_focused(ui) == kui_child_id(menu, kui_key("m-hidden")), "Down, Down");
    CHECK((key(ui, KUI_KEY_ENTER, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.msg == SAMPLE_COMMAND && m.value == 3, "Enter on an item");
    /* Right opens a submenu; Left asks to close it */
    key(ui, KUI_KEY_DOWN, 0);
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.msg == SAMPLE_RECENT, "Right on Recent");
    st.recent = true;
    FRAME();
    check_incremental(ui, &inc, "the submenu");
    kui_id recent = SHELL_ID("recent-menu");
    struct gfx_rect rr = rect_of(ui, recent), ir = rect_of(ui, kui_child_id(menu, kui_key("m-recent")));
    CHECK(rr.x == ir.x + ir.w, "the submenu " RECT_FMT " beside its item " RECT_FMT,
          RECT_ARGS(rr), RECT_ARGS(ir));
    CHECK(kui_focused(ui) == kui_child_id(recent, kui_key("r-1")), "the submenu took the keys");
    CHECK((key(ui, KUI_KEY_LEFT, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.msg == SAMPLE_RECENT && m.what == KUI_WHAT_CLOSE && m.element == recent,
          "Left closes the submenu");
    st.recent = false;
    FRAME();
    {
        static char text[8192];
        kui_meaning(ui, text, sizeof text);
        const char *item = strstr(text, "state=focused");
        CHECK(item != NULL && strstr(text, "menuitem id=") != NULL &&
              strstr(item - 120 > text ? item - 120 : text, "menuitem") != NULL,
              "the keys didn't go back into the menu");
    }
    /* a click on a disabled item: nothing; a click outside: close, and the
     * click goes no further */
    click(ui, rect_of(ui, kui_child_id(menu, kui_key("m-print"))));
    CHECK(!kui_message(ui, &m), "a disabled item ran");
    struct gfx_rect nav = rect_of(ui, SHELL_ID("shell", "main", "sidebar"));
    click(ui, gfx_rect_make(nav.x + 20, nav.y + nav.h - 20, 1, 1));
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_CLOSE && m.element == menu,
          "a click outside the menu");
    CHECK(!kui_message(ui, &m), "the click outside reached the page");
    st.menu = 0;
    FRAME();
    check_incremental(ui, &inc, "the menu closed");
    CHECK(kui_focused(ui) == file, "the keys didn't go back to File");

    /* Esc closes the drop-down's list; the list chooses */
    kui_id size = SHELL_ID("shell", "toolbar", "size");
    click(ui, rect_of(ui, size));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_SIZE && m.value == 1, "the drop-down");
    st.sizes = true;
    FRAME();
    kui_id list = SHELL_ID("size-list");
    CHECK(kui_focused(ui) == kui_child_id(list, kui_key_n("choice", 1)), "the chosen row has "
          "the keys");
    struct gfx_rect lr = rect_of(ui, list), sr = rect_of(ui, size);
    CHECK(lr.y == sr.y || lr.y + lr.h == 400, "the list over its field");
    CHECK((key(ui, KUI_KEY_ESCAPE, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.what == KUI_WHAT_CLOSE && m.element == list, "Esc on the list");
    click(ui, rect_of(ui, kui_child_id(list, kui_key_n("choice", 2))));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_SIZE_PICK && m.value == 2, "a choice");
    st.sizes = false;
    st.size = 2;
    FRAME();
    check_incremental(ui, &inc, "a size chosen");

    /* tabs and the sidebar: arrows choose */
    kui_id tab0 = SHELL_ID("shell", "main", "content", "tabs", "tab-0");
    kui_act(ui, tab0, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.msg == SAMPLE_TAB && m.value == 1, "Right on a tab");
    kui_id nav0 = kui_child_id(SHELL_ID("shell", "main", "sidebar"), kui_key_n("nav", 0));
    kui_act(ui, nav0, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    CHECK((key(ui, KUI_KEY_DOWN, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.msg == SAMPLE_NAV && m.value == 1, "Down in the sidebar");
    st.tab = 1;
    st.nav = 1;
    FRAME();
    check_incremental(ui, &inc, "tabs and sidebar");

    /* a dialog: the page behind takes nothing, Tab stays in it, Esc asks
     * to close it, and the keys come back after */
    kui_act(ui, file, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    st.dialog = true;
    FRAME();
    check_incremental(ui, &inc, "the dialog");
    kui_id dialog = SHELL_ID("save");
    kui_id cancel = kui_child_id(kui_child_id(dialog, kui_key("buttons")), kui_key("cancel"));
    CHECK(kui_focused(ui) == cancel, "the dialog took the keys");
    click(ui, rect_of(ui, nav0));
    CHECK(!kui_message(ui, &m), "the page behind a dialog took a click");
    for (int i = 0; i < 5; i++)
        key(ui, KUI_KEY_TAB, 0);
    int32_t f = -1;
    {
        kui_id ids[3] = { cancel, kui_child_id(kui_child_id(dialog, kui_key("buttons")),
                                              kui_key("discard")),
                          kui_child_id(kui_child_id(dialog, kui_key("buttons")),
                                       kui_key("save-now")) };
        for (int i = 0; i < 3; i++)
            if (kui_focused(ui) == ids[i])
                f = i;
    }
    CHECK(f >= 0, "Tab left the dialog");
    CHECK((key(ui, KUI_KEY_ESCAPE, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.what == KUI_WHAT_CLOSE && m.element == dialog, "Esc on the dialog");
    st.dialog = false;
    FRAME();
    check_incremental(ui, &inc, "the dialog gone");
    CHECK(kui_focused(ui) == file, "the keys didn't come back from the dialog");

    /* the meaning tree: pop-ups under the window, with their roles */
    st.menu = 1;
    st.dialog = true;
    FRAME();
    static char text[32768];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "\n  menu id=") && strstr(text, "\n  dialog id=") &&
          strstr(text, "menuitem id=") && strstr(text, "name=\"Show hidden files\" state=checked") &&
          strstr(text, "menutitle id=") && strstr(text, "dropdown id=") &&
          strstr(text, "tab id=") && strstr(text, "navitem id=") &&
          strstr(text, "name=\"Save changes?\""), "meaning:\n%s", text);
    check_incremental(ui, &inc, "menu and dialog at once");

#undef FRAME
    free(inc.pixels);
    kui_destroy(ui);

    /* a grid cell with no height (found by the fuzzer): its lines are
     * inside it, so it draws nothing - none left behind when it goes. The
     * fuzzer's shape: a row 2 pixels tall, padded, so the cell sits below
     * it with no height (with something spilling out of it, so it is
     * painted), and the row's own damage doesn't reach it. */
    {
        kui_ui *cu = new_ui();
        struct canvas cc;
        canvas_init(&cc, 120, 60);
        for (int shown = 1; shown >= 0; shown--) {
            kui_begin(cu, 120, 60);
            kui_row(cu, KUI_KEY("row"), .pad = KUI_EDGES(15), .width = KUI_GROW,
                    .height = KUI_FIXED(2))
                if (shown)
                    kui_cell(cu, KUI_KEY("c"), .width = KUI_FIXED(60))
                        kui_box(cu, .width = KUI_FIXED(20), .height = KUI_FIXED(20),
                                .background = KUI_TOKEN(KUI_C_ACCENT));
            CHECK(kui_end(cu) == 0, "a cell frame");
            check_incremental(cu, &cc, shown ? "a cell with no height" : "the cell gone");
        }
        free(cc.pixels);
        kui_destroy(cu);
    }

    /* the scale changed between frames (found by the fuzzer): the pop-up
     * is drawn at once at the new size - its shadow reaching further - so
     * when it closes, all of that is redrawn, not only its old area. A
     * window with nothing else in it, so nothing else hides the leftover. */
    ui = new_ui();
    canvas_init(&inc, 200, 120);
    for (int open = 1; open >= 0; open--) {
        kui_begin(ui, 200, 120);
        if (open)
            kui_menu(ui, KUI_KEY("m")) kui_menu_item(ui, "Item", KUI_KEY("i"));
        CHECK(kui_end(ui) == 0, "a menu frame");
        check_incremental(ui, &inc, open ? "a lone menu" : "the menu closed after a scale "
                                                           "change");
        if (open) {
            kui_set_scale(ui, 200);
            check_incremental(ui, &inc, "the menu at 200%");
        }
    }
    free(inc.pixels);
    kui_destroy(ui);
}

static void pointer(kui_ui *ui, uint32_t kind, int32_t x, int32_t y)
{
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = 1 };
    kui_event(ui, &e);
}

static void test_layout_scene(const struct kui_theme *dark, const struct kui_theme *light)
{
    static struct gfx_surface picture;
    for (size_t g = 0; g < SAMPLE_LAYOUT_GOLDENS; g++) {
        const struct sample_layout_golden *gold = &sample_layout_goldens[g];
        kui_ui *ui = new_ui();
        int32_t w, h;
        CHECK(sample_layout_scene(ui, gold->light ? light : dark, gold->scale, gold->state,
                                  &picture, &w, &h) == 0, "the layout scene failed");
        struct canvas c;
        canvas_init(&c, w, h);
        kui_paint(ui, &c.s, true);
        canvas_write(&c, gold->name);
        uint64_t got = canvas_hash(&c);
        CHECK(got == gold->hash, "golden %s: 0x%016llx, expected 0x%016llx", gold->name,
              (unsigned long long)got, (unsigned long long)gold->hash);
        free(c.pixels);
        kui_destroy(ui);
    }

    kui_ui *ui = new_ui();
    sample_picture(&picture);
    struct sample_layout st = sample_layout_state(0);
    struct canvas inc;
    canvas_init(&inc, 640, 400);
#define FRAME() do { kui_begin(ui, 640, 400); sample_layout_view(ui, &st, &picture); \
                     CHECK(kui_end(ui) == 0, "layout frame"); } while (0)
    FRAME();
    check_incremental(ui, &inc, "layout");
    struct kui_msg m;
    kui_id root = kui_child_id(0, kui_key("kui-root"));
    kui_id layout = kui_child_id(root, kui_key("layout"));
    kui_id split = kui_child_id(layout, kui_key("split"));
    kui_id toast = kui_child_id(root, kui_key("toast"));

    /* a rounded picture: its corner pixel is the page's, its middle the
     * picture's, and a pixel on the curve between the two */
    {
        kui_id rounded = kui_child_id(kui_child_id(kui_child_id(layout, kui_key("content")),
                                                   kui_key("pictures")), kui_key("rounded"));
        struct gfx_rect ir = rect_of(ui, rounded);
        struct canvas full;
        canvas_init(&full, 640, 400);
        kui_paint(ui, &full.s, true);
        uint32_t page = full.pixels[(ir.y + ir.h + 2) * 640 + ir.x + ir.w / 2];
        uint32_t corner = full.pixels[ir.y * 640 + ir.x + ir.w - 1];
        uint32_t middle = full.pixels[(ir.y + ir.h / 2) * 640 + ir.x + ir.w / 2];
        uint32_t curve = full.pixels[(ir.y + 3) * 640 + ir.x + ir.w - 4];  /* half in */
        CHECK(ir.w == 64 && corner == page && middle != page && curve != page &&
              curve != middle, "a rounded picture " RECT_FMT ": page %08x corner %08x "
              "curve %08x middle %08x", RECT_ARGS(ir), page, corner, curve, middle);
        free(full.pixels);
    }

    /* the toast: in the corner, 300-360 wide, and it doesn't take the keys */
    struct gfx_rect tr = rect_of(ui, toast);
    CHECK(tr.x + tr.w == 640 - 16 && tr.y + tr.h == 400 - 16 && tr.w >= 300 && tr.w <= 360,
          "the toast " RECT_FMT, RECT_ARGS(tr));
    CHECK(kui_focused(ui) == 0, "the toast took the keys");

    /* the splitter: taken anywhere, it moves with the pointer, kept in
     * its range; nothing is sent until the pointer moves */
    struct gfx_rect sr = rect_of(ui, split);
    CHECK(sr.w == 8 && sr.h == 400, "the splitter " RECT_FMT, RECT_ARGS(sr));
    pointer(ui, KUI_EV_POINTER_MOVE, sr.x + 2, 200);
    pointer(ui, KUI_EV_POINTER_DOWN, sr.x + 2, 200);
    CHECK(!kui_message(ui, &m), "a press on the splitter sent something");
    pointer(ui, KUI_EV_POINTER_MOVE, sr.x + 42, 210);
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_SPLIT && m.value == 220, "dragged 40: %d",
          (int)m.value);
    pointer(ui, KUI_EV_POINTER_MOVE, 630, 210);
    CHECK(kui_message(ui, &m) && m.value == 300, "dragged past the end: %d", (int)m.value);
    pointer(ui, KUI_EV_POINTER_MOVE, 5, 210);
    CHECK(kui_message(ui, &m) && m.value == 120, "dragged past the start: %d", (int)m.value);
    pointer(ui, KUI_EV_POINTER_UP, 5, 210);
    CHECK(!kui_message(ui, &m), "letting go sent something");
    st.pane = 120;
    FRAME();
    check_incremental(ui, &inc, "the pane narrower");
    /* keys: by 10 points, Home and End */
    CHECK(kui_act(ui, split, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus the splitter");
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE) && kui_message(ui, &m) && m.value == 130,
          "Right on the splitter");
    CHECK(!(key(ui, KUI_KEY_LEFT, 0) & KUI_MESSAGE) || (kui_message(ui, &m) && m.value == 120),
          "Left at the start");
    CHECK((key(ui, KUI_KEY_END, 0) & KUI_MESSAGE) && kui_message(ui, &m) && m.value == 300,
          "End on the splitter");
    CHECK(!(key(ui, KUI_KEY_DOWN, 0) & KUI_MESSAGE), "Down moved a side-by-side splitter");
    /* an agent sets it (kept in range); it can't press it */
    CHECK(kui_act_value(ui, split, 9999, KUI_SOURCE_AGENT, 7) == 0 && kui_message(ui, &m) &&
          m.value == 300 && m.source == KUI_SOURCE_AGENT && m.agent == 7, "an agent's size");
    CHECK(kui_act(ui, split, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -ENOSYS, "press a splitter");

    /* crumbs say which; the room after them asks to type a path */
    kui_id path = kui_child_id(kui_child_id(layout, kui_key("content")), kui_key("path"));
    click(ui, rect_of(ui, kui_child_id(path, kui_key_n("kui-crumb", 1))));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_CRUMB && m.value == 1, "a crumb");
    struct gfx_rect er = rect_of(ui, kui_child_id(path, kui_key("kui-edit")));
    CHECK(er.w > 100, "the room after the crumbs " RECT_FMT, RECT_ARGS(er));
    click(ui, er);
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_CRUMB_EDIT, "beside the crumbs");

    /* an expander: its header asks to close it (and Enter too) */
    kui_id storage = kui_child_id(kui_child_id(layout, kui_key("pane")), kui_key("storage"));
    kui_id header = kui_child_id(storage, kui_key("kui-header"));
    click(ui, rect_of(ui, header));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_STORAGE && m.value == 0, "the open header");
    CHECK((key(ui, KUI_KEY_ENTER, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.msg == SAMPLE_STORAGE && m.value == 0, "Enter on the header");
    st.storage = false;
    st.network = true;
    FRAME();
    check_incremental(ui, &inc, "the expanders swapped");
    CHECK(rect_of(ui, kui_child_id(storage, kui_key("kui-body"))).w == -1, "a closed body");

    /* a segment chosen: the hairline moves */
    st.range = 2;
    FRAME();
    check_incremental(ui, &inc, "another segment");

    /* the toast: a click elsewhere or Esc leaves it; a click on it sends
     * it away (and goes no further) */
    click(ui, gfx_rect_make(400, 60, 1, 1));
    CHECK(!kui_message(ui, &m), "a click elsewhere closed the toast");
    key(ui, KUI_KEY_ESCAPE, 0);
    CHECK(!kui_message(ui, &m) || m.element != toast, "Esc closed the toast");
    tr = rect_of(ui, toast);
    click(ui, gfx_rect_make(tr.x + 40, tr.y + tr.h - 12, 1, 1));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_TOAST && m.what == KUI_WHAT_CLOSE &&
          m.element == toast, "a click on the toast");
    CHECK(!kui_message(ui, &m), "the toast's click went further");
    CHECK(kui_act(ui, toast, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == 0 && kui_message(ui, &m) &&
          m.what == KUI_WHAT_CLOSE && m.agent == 3, "an agent sends the toast away");

    /* the meaning tree */
    static char text[1 << 16];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "separator id=") && strstr(text, "name=\"Pane width\"") &&
          strstr(text, "value=300") == NULL && strstr(text, "crumb id=") &&
          strstr(text, "name=\"Reports\" state=current") && strstr(text, "status id=") &&
          strstr(text, "name=\"DISPLAY\"") && strstr(text, "name=\"Storage\"") &&
          strstr(text, "name=\"Network\" state=open"), "meaning:\n%s", text);

    st.toast = false;
    st.empty = true;
    FRAME();
    check_incremental(ui, &inc, "an empty page, the toast gone");
#undef FRAME
    free(inc.pixels);
    kui_destroy(ui);

    /* painted into a surface smaller than the window (a program's slip):
     * nothing is drawn past it - the rounded picture's corners, written
     * pixel by pixel, included (ASan would see a write past it) */
    {
        kui_ui *su = new_ui();
        int32_t sw, sh;
        CHECK(sample_layout_scene(su, dark, 100, 0, &picture, &sw, &sh) == 0, "the scene");
        struct canvas small;
        canvas_init(&small, 230, 200);  /* ends inside the first picture */
        kui_paint(su, &small.s, true);
        free(small.pixels);
        kui_destroy(su);
    }

    /* a group's caption cut at a character's start, not in its middle */
    ui = new_ui();
    char title[200];
    memset(title, 'a', 127);
    memcpy(title + 127, "\xC3\xA9 more", 8);    /* an e-acute across the 128-byte edge */
    kui_begin(ui, 300, 200);
    kui_group(ui, title, KUI_KEY("g")) kui_text(ui, "x");
    CHECK(kui_end(ui) == 0, "a long group title");
    kui_meaning(ui, text, sizeof text);
    char want[140];
    memset(want, 'A', 127);
    memcpy(want + 127, "\"", 2);
    CHECK(strstr(text, want) != NULL, "the caption's cut:\n%s", text);
    kui_destroy(ui);
}

/* A control given a width narrower than its template's draws in that
 * width (a 100-point text box, not the template's 200: before TK2g its
 * face ran past it over its neighbours). */
static void test_control_width(void)
{
    kui_ui *ui = new_ui();
    kui_begin(ui, 300, 60);
    kui_row(ui, KUI_KEY("row"), .pad = KUI_EDGES(10)) {
        kui_field(ui, "abc", KUI_KEY("f"), .width = KUI_FIXED(100));
        kui_spinbox(ui, KUI_KEY("s"), .value = 3, .width = KUI_FIXED(60));
        kui_textarea(ui, "notes", KUI_KEY("b"), .height = KUI_FIXED(30), .width = KUI_FIXED(60));
    }
    CHECK(kui_end(ui) == 0, "a narrow box");
    struct canvas c;
    canvas_init(&c, 300, 60);
    kui_paint(ui, &c.s, true);
    uint32_t window = c.pixels[2 * 300 + 2];
    /* the text box ends at 110, the spin box at 170: the faces' top row
     * stays inside (their templates are 200 and 100 points wide) */
    CHECK(c.pixels[10 * 300 + 120] != window,
          "the spin box drew no face at 120: %08x", c.pixels[10 * 300 + 120]);
    /* the 30-point text area (its template's least is 100) draws nothing
     * under itself */
    struct gfx_rect br = rect_of(ui, kui_child_id(kui_child_id(kui_child_id(0,
                                 kui_key("kui-root")), kui_key("row")), kui_key("b")));
    CHECK(br.h == 30 && c.pixels[(br.y + br.h + 2) * 300 + br.x + 30] == window,
          "a text area drew past its height " RECT_FMT ": %08x", RECT_ARGS(br),
          c.pixels[(br.y + br.h + 2) * 300 + br.x + 30]);
    CHECK(c.pixels[10 * 300 + 250] == window && c.pixels[30 * 300 + 260] == window,
          "a box drew past its width: %08x %08x", c.pixels[10 * 300 + 250],
          c.pixels[30 * 300 + 260]);
    free(c.pixels);
    kui_destroy(ui);
}

static void test_dates(void)
{
    char out[11];
    CHECK(kui_date_add_days(20261231, 1) == 20270101 && kui_date_add_days(20240228, 1) == 20240229 &&
          kui_date_add_days(20230228, 1) == 20230301 && kui_date_add_days(20000301, -1) == 20000229 &&
          kui_date_add_days(19000301, -1) == 19000228 && kui_date_add_days(19700101, -1) == 19691231,
          "adding days");
    CHECK(kui_date_add_days(99991231, 1) == 0 && kui_date_add_days(10101, -1) == 0 &&
          kui_date_add_days(20260231, 1) == 0 && kui_date_add_days(10101, 3652058) == 99991231,
          "the ends of the range");
    CHECK(kui_date_add_months(20260131, 1) == 20260228 && kui_date_add_months(20240229, 12) == 20250228 &&
          kui_date_add_months(20260315, -3) == 20251215 && kui_date_add_months(99991201, 1) == 0 &&
          kui_date_add_months(10115, -1) == 0, "adding months");
    int32_t d = 7;
    CHECK(kui_date_parse("2026-12-16", 10, &d) && d == 20261216 && !kui_date_parse("2026-02-30", 10, &d) &&
          !kui_date_parse("2026-1-16", 9, &d) && !kui_date_parse("2026/12/16", 10, &d) &&
          !kui_date_parse("0000-01-01", 10, &d) && !kui_date_parse(NULL, 10, &d) && d == 20261216,
          "parsing dates");
    kui_date_format(10101, out);
    CHECK(strcmp(out, "0001-01-01") == 0, "formatting: %s", out);
    kui_date_format(20261301, out);
    CHECK(out[0] == '\0', "formatting a bad date");
}

static void test_choose_scene(const struct kui_theme *dark, const struct kui_theme *light)
{
    for (size_t g = 0; g < SAMPLE_CHOOSE_GOLDENS; g++) {
        const struct sample_choose_golden *gold = &sample_choose_goldens[g];
        kui_ui *ui = new_ui();
        int32_t w, h;
        CHECK(sample_choose_scene(ui, gold->light ? light : dark, gold->scale, gold->state, &w,
                                  &h) == 0, "the choosing scene failed");
        struct canvas c;
        canvas_init(&c, w, h);
        kui_paint(ui, &c.s, true);
        canvas_write(&c, gold->name);
        uint64_t got = canvas_hash(&c);
        CHECK(got == gold->hash, "golden %s: 0x%016llx, expected 0x%016llx", gold->name,
              (unsigned long long)got, (unsigned long long)gold->hash);
        free(c.pixels);
        kui_destroy(ui);
    }

    kui_ui *ui = new_ui();
    struct sample_choose st = sample_choose_state(0);
    struct canvas inc;
    canvas_init(&inc, 640, 400);
#define FRAME() do { kui_begin(ui, 640, 400); sample_choose_view(ui, &st); \
                     CHECK(kui_end(ui) == 0, "choose frame"); } while (0)
    FRAME();
    check_incremental(ui, &inc, "choose");
    struct kui_msg m;
    kui_id choose = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("choose"));
    kui_id cal = kui_child_id(choose, kui_key("calendar"));
    kui_id days = kui_child_id(cal, kui_key("kui-days"));
    kui_id values = kui_child_id(choose, kui_key("values"));
#define DAY(d) kui_child_id(days, kui_key_n("kui-day", (d)))

    /* the grid: six weeks from Monday 30 November, 38 x 30 cells */
    struct gfx_rect first = rect_of(ui, DAY(20261130)), next = rect_of(ui, DAY(20261201));
    struct gfx_rect last = rect_of(ui, DAY(20270110)), dr = rect_of(ui, days);
    CHECK(first.x == dr.x && first.y == dr.y && first.w == 38 && first.h == 30 &&
          next.x == first.x + 38 && last.x == first.x + 6 * 38 && last.y == first.y + 5 * 30 &&
          rect_of(ui, DAY(20270111)).w == -1, "the grid " RECT_FMT " " RECT_FMT " " RECT_FMT,
          RECT_ARGS(first), RECT_ARGS(next), RECT_ARGS(last));

    /* a click chooses and gives the calendar the keys; the keys move */
    click(ui, rect_of(ui, DAY(20261222)));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_DAY && m.value == 20261222 && kui_focused(ui) == days,
          "a click on a day");
    struct { uint32_t key; int32_t want; } moves[] = {
        { KUI_KEY_RIGHT, 20261219 }, { KUI_KEY_LEFT, 20261217 }, { KUI_KEY_UP, 20261211 },
        { KUI_KEY_DOWN, 20261225 }, { KUI_KEY_PAGE_DOWN, 20270118 }, { KUI_KEY_PAGE_UP, 20261118 },
        { KUI_KEY_HOME, 20261201 }, { KUI_KEY_END, 20261231 },
    };
    for (size_t k = 0; k < sizeof moves / sizeof moves[0]; k++)
        CHECK((key(ui, moves[k].key, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
              m.msg == SAMPLE_DAY && m.value == moves[k].want, "key %u: %d, not %d",
              (unsigned)moves[k].key, (int)m.value, (int)moves[k].want);
    /* the month buttons */
    click(ui, rect_of(ui, kui_child_id(kui_child_id(cal, kui_key("kui-head")), kui_key("kui-next"))));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_MONTH && m.value == 1, "next month");
    /* an agent chooses a date; a bad one is refused */
    CHECK(kui_act_value(ui, days, 20270203, KUI_SOURCE_AGENT, 5) == 0 && kui_message(ui, &m) &&
          m.value == 20270203 && m.agent == 5, "an agent's date");
    CHECK(kui_act_value(ui, days, 20270230, KUI_SOURCE_AGENT, 5) == -ERANGE, "a bad date");
    /* the program moves on: the ring follows the chosen day */
    st.chosen = 20261231;
    FRAME();
    check_incremental(ui, &inc, "another day chosen");

    /* the time picker: shown as 14:30; the arrows step 15 minutes; typed */
    kui_id when = kui_child_id(values, kui_key("when"));
    kui_id time = kui_child_id(when, kui_key("time"));
    kui_act(ui, time, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    CHECK((key(ui, KUI_KEY_UP, 0) & KUI_MESSAGE) && kui_message(ui, &m) && m.element == time &&
          m.value == 885, "Up on the time");
    st.time = 885;
    FRAME();
    struct { const char *typed; int32_t want; } times[] = {
        { "9", 540 }, { "0930", 570 }, { "7:05", 425 }, { "23:59", 1439 }, { "0:00", 0 },
    };
    for (size_t k = 0; k < sizeof times / sizeof times[0]; k++) {
        key(ui, 'a', KUI_MOD_CTRL);
        type(ui, times[k].typed);
        CHECK((key(ui, KUI_KEY_ENTER, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
              m.element == time && m.value == times[k].want, "typed %s: %d", times[k].typed,
              (int)m.value);
        st.time = times[k].want;
        FRAME();
    }
    const char *bad[] = { "24:00", "12:60", "1:5", "12345", ":30", "1:2:3" };
    for (size_t k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        key(ui, 'a', KUI_MOD_CTRL);
        type(ui, bad[k]);
        key(ui, KUI_KEY_ENTER, 0);
        CHECK(!kui_message(ui, &m), "%s was taken as a time (%d)", bad[k], (int)m.value);
        key(ui, KUI_KEY_ESCAPE, 0);
    }

    /* swatches: a click, arrows, the link */
    kui_id colours = kui_child_id(values, kui_key("colours"));
    click(ui, rect_of(ui, kui_child_id(colours, kui_key_n("kui-swatch", 4))));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_COLOUR && m.value == 4, "a swatch");
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE) && kui_message(ui, &m) && m.value == 5,
          "Right on a swatch");
    click(ui, rect_of(ui, kui_child_id(colours, kui_key("kui-more"))));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_MORE, "More colours");
    st.colour = 5;
    FRAME();
    check_incremental(ui, &inc, "another colour");

    /* words: Ctrl+arrows and Ctrl+Backspace */
    kui_id words = kui_child_id(values, kui_key("words"));
    kui_act(ui, words, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key(ui, KUI_KEY_END, 0);
    key(ui, KUI_KEY_LEFT, KUI_MOD_CTRL);                /* before "fox" */
    CHECK((key(ui, KUI_KEY_BACKSPACE, KUI_MOD_CTRL) & KUI_MESSAGE) &&
          text_msg(ui, words, "the quick fox", KUI_EDIT_CHANGED), "Ctrl+Backspace");
    key(ui, KUI_KEY_HOME, 0);
    key(ui, KUI_KEY_RIGHT, KUI_MOD_CTRL);               /* before "quick" */
    CHECK((key(ui, KUI_KEY_DELETE, KUI_MOD_CTRL) & KUI_MESSAGE) &&
          text_msg(ui, words, "the fox", KUI_EDIT_CHANGED), "Ctrl+Delete");
    key(ui, KUI_KEY_END, 0);
    key(ui, KUI_KEY_LEFT, KUI_MOD_CTRL | KUI_MOD_SHIFT); /* "fox" chosen */
    CHECK((type(ui, "cat") & KUI_MESSAGE) && text_msg(ui, words, "the cat", KUI_EDIT_CHANGED),
          "Ctrl+Shift+Left chose a word");
    strcpy(st.words, "the cat");
    FRAME();

    /* the column splitter: sizes the header before it */
    kui_id table = kui_child_id(values, kui_key("table"));
    struct gfx_rect sr = rect_of(ui, kui_child_id(table, kui_key("h-split")));
    struct gfx_rect hr = rect_of(ui, kui_child_id(table, kui_key("h-name")));
    CHECK(sr.x == hr.x + hr.w && sr.h == hr.h, "the header's splitter " RECT_FMT " " RECT_FMT,
          RECT_ARGS(sr), RECT_ARGS(hr));
    pointer(ui, KUI_EV_POINTER_MOVE, sr.x + 4, sr.y + 10);
    pointer(ui, KUI_EV_POINTER_DOWN, sr.x + 4, sr.y + 10);
    pointer(ui, KUI_EV_POINTER_MOVE, sr.x + 24, sr.y + 12);
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_COLUMN && m.value == 180, "a column wider: %d",
          (int)m.value);
    pointer(ui, KUI_EV_POINTER_UP, sr.x + 24, sr.y + 12);
    CHECK(!kui_message(ui, &m), "letting go of the column");
    st.column = 180;
    FRAME();
    check_incremental(ui, &inc, "a wider column");

    /* the date picker: its button, then its pop-up above it with the keys */
    kui_id date = kui_child_id(when, kui_key("date"));
    click(ui, rect_of(ui, kui_child_id(date, kui_key("kui-open"))));
    CHECK(kui_message(ui, &m) && m.msg == SAMPLE_DATE_OPEN, "the date's button");
    st.picking = true;
    FRAME();
    check_incremental(ui, &inc, "the date's calendar");
    kui_id flyout = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("date-flyout"));
    kui_id pick = kui_child_id(kui_child_id(flyout, kui_key("pick")), kui_key("kui-days"));
    struct gfx_rect fr = rect_of(ui, flyout), pr = rect_of(ui, date);
    CHECK(fr.y + fr.h <= pr.y || fr.y >= pr.y + pr.h, "the pop-up " RECT_FMT " by " RECT_FMT,
          RECT_ARGS(fr), RECT_ARGS(pr));
    CHECK(kui_focused(ui) == pick, "the pop-up's calendar has the keys");
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.msg == SAMPLE_DATE_PICK && m.value == 20270101, "a key in the pop-up");
    CHECK((key(ui, KUI_KEY_ESCAPE, 0) & KUI_MESSAGE) && kui_message(ui, &m) &&
          m.what == KUI_WHAT_CLOSE && m.element == flyout, "Esc on the pop-up");

    /* the meaning tree */
    static char text[1 << 16];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "calendar id=") && strstr(text, "value=\"2026-12-31\"") &&
          strstr(text, "name=\"2026-12-16\" state=today") &&
          strstr(text, "name=\"2026-12-04\" state=events") && strstr(text, "popup id=") &&
          strstr(text, "swatch id=") && strstr(text, "name=\"#14B8A6\" state=selected"),
          "meaning:\n%s", text);
    st.picking = false;
    FRAME();
    check_incremental(ui, &inc, "the pop-up closed");
#undef DAY
#undef FRAME
    free(inc.pixels);
    kui_destroy(ui);

    /* a bad month draws nothing and says so; a calendar at year 1 starts
     * on the 1st (there is no day before it) */
    ui = new_ui();
    struct kui_month wrong = { .size = sizeof wrong, .year = 2026, .month = 13 };
    kui_begin(ui, 300, 300);
    kui_calendar(ui, kui_key("c"), &wrong, 1, 2);
    CHECK(kui_end(ui) == -EINVAL && kui_element_count(ui) == 1, "a bad month");
    struct kui_month one = { .size = sizeof one, .year = 1, .month = 1, .chosen = 10101 };
    kui_begin(ui, 300, 300);
    kui_calendar(ui, kui_key("c"), &one, 1, 2);
    CHECK(kui_end(ui) == 0, "year 1");
    kui_id d1 = kui_child_id(kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                                       kui_key("c")), kui_key("kui-days")),
                             kui_key_n("kui-day", 10101));
    CHECK(kui_act(ui, kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("c")),
                                   kui_key("kui-days")), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0 &&
          !(key(ui, KUI_KEY_LEFT, 0) & KUI_MESSAGE) && rect_of(ui, d1).w == 38,
          "before year 1");
    kui_destroy(ui);
}

/* ---------------------------------------------------- TK3: the app -- */

static struct kui_event app_none = { .size = sizeof(struct kui_event) };

/* An app to test the loop with: its state counts what happened. */
enum { T_ONCE = 10, T_REPEAT, T_POST, T_CLOSE, T_SET, T_UNDO_IN_UPDATE };
struct tstate {
    int32_t once, repeat, closes, value;
    int32_t posts[4];                   /* per thread: the last value seen   */
    bool    in_order;
    int32_t undo_in_update;             /* kui_undoable's answer after undo   */
};
static int view_calls;

static void t_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    view_calls++;
    kui_button(ui, "Set", KUI_KEY("set"), .msg = T_SET);
}

static void t_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct tstate *s = state;
    switch (m->msg) {
    case T_ONCE:   s->once++; break;
    case T_REPEAT: s->repeat++; break;
    case T_CLOSE:  s->closes++; CHECK(m->what == KUI_WHAT_CLOSE, "close's what"); break;
    case T_SET:    s->value++; kui_undoable(app); break;
    case T_UNDO_IN_UPDATE:
        kui_undo(app);
        s->undo_in_update = kui_undoable(app);
        break;
    case T_POST: {
        int t = (int)(m->value >> 32), v = (int)(m->value & 0xFFFFFFFF);
        CHECK(m->source == KUI_SOURCE_PROGRAM, "a post's source");
        if (t >= 0 && t < 4) {
            if (v != s->posts[t] + 1)
                s->in_order = false;
            s->posts[t] = v;
        }
        break;
    }
    default: break;
    }
}

struct poster { kui_app *app; int thread; };
static void *post_thread(void *arg)
{
    struct poster *p = arg;
    for (int v = 1; v <= 200; v++)
        while (kui_post(p->app, T_POST, (int64_t)p->thread << 32 | v) == -ENOSPC)
            sched_yield();              /* the UI thread is behind: wait */
    return NULL;
}

static int wakes;
static void count_wake(void *user)
{
    (void)user;
    __atomic_add_fetch(&wakes, 1, __ATOMIC_RELAXED);
}

static void type_into(kui_app *app, const char *text)
{
    for (const char *c = text; *c != '\0'; c++) {
        struct kui_event t = { .size = sizeof t, .kind = KUI_EV_TEXT, .text = c, .text_len = 1 };
        kui_app_event(app, &t);
        kui_app_frame(app, 480, 360);
    }
}

static void test_app(void)
{
    int fail = counter_selftest();
    CHECK(fail == 0, "the counter's self-test: check %d", fail);
    fail = todo_selftest();
    CHECK(fail == 0, "the to-do list's self-test: check %d", fail);

    static struct tstate s;
    s.in_order = true;
    struct kui_app_def def = { .size = sizeof def, .state = &s, .state_size = sizeof s,
                               .view = t_view, .update = t_update, .close_msg = T_CLOSE };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "kui_app_create");
    struct kui_app_def bad = def;
    bad.view = NULL;
    kui_app *none = NULL;
    CHECK(kui_app_create(&bad, &none) == -EINVAL && none == NULL, "an app without a view");

    /* a frame only when something changed */
    view_calls = 0;
    CHECK(kui_app_frame(app, 200, 100) == 0 && view_calls == 1, "the first frame");
    CHECK(kui_app_frame(app, 200, 100) == 0 && view_calls == 1, "a frame for nothing");
    kui_app_frame(app, 300, 100);
    CHECK(view_calls == 2, "a frame for a new size");

    /* timers */
    CHECK(kui_timer_start(app, 0, 10, false) == -EINVAL &&
          kui_timer_start(app, T_ONCE, 0, false) == -EINVAL &&
          kui_timer_start(app, T_ONCE, 86400001, false) == -EINVAL, "bad timers");
    kui_app_tick(app, 1000);
    int once = kui_timer_start(app, T_ONCE, 100, false);
    int repeat = kui_timer_start(app, T_REPEAT, 30, true);
    CHECK(once > 0 && repeat > 0 && once != repeat, "two timers");
    CHECK(kui_app_tick(app, 1029) == 1 && s.repeat == 0, "too early");
    kui_app_tick(app, 1030);
    CHECK(s.repeat == 1 && s.once == 0, "the repeating one");
    kui_app_tick(app, 1100);
    CHECK(s.once == 1 && s.repeat == 2, "both (once %d, repeat %d)", (int)s.once,
          (int)s.repeat);
    kui_app_tick(app, 1300);
    CHECK(s.once == 1 && s.repeat == 3, "a once timer fires once; a late one fires once");
    CHECK(!kui_timer_stop(app, once) && kui_timer_stop(app, repeat) &&
          !kui_timer_stop(app, repeat), "stopping timers");
    CHECK(kui_app_tick(app, 2000) == UINT32_MAX && s.repeat == 3, "nothing left to wait for");
    int ids[KUI_MAX_TIMERS];
    for (int i = 0; i < KUI_MAX_TIMERS; i++)
        ids[i] = kui_timer_start(app, T_ONCE, 1000, false);
    CHECK(kui_timer_start(app, T_ONCE, 1000, false) == -E2BIG, "too many timers");
    for (int i = 0; i < KUI_MAX_TIMERS; i++)
        kui_timer_stop(app, ids[i]);

    /* posts: four threads, 200 each, every one taken in order */
    kui_app_set_wake(app, count_wake, NULL);
    pthread_t threads[4];
    struct poster posters[4];
    for (int t = 0; t < 4; t++) {
        posters[t] = (struct poster){ app, t };
        pthread_create(&threads[t], NULL, post_thread, &posters[t]);
    }
    for (int spins = 0; spins < 10000000; spins++) {
        kui_app_tick(app, 2000);
        if (s.posts[0] == 200 && s.posts[1] == 200 && s.posts[2] == 200 && s.posts[3] == 200)
            break;
    }
    for (int t = 0; t < 4; t++)
        pthread_join(threads[t], NULL);
    kui_app_tick(app, 2000);
    CHECK(s.in_order && s.posts[0] == 200 && s.posts[3] == 200 && wakes >= 800,
          "posts from threads: in order %d, last %d %d, wakes %d", s.in_order,
          (int)s.posts[0], (int)s.posts[3], wakes);
    kui_app_set_wake(app, NULL, NULL);
    for (int i = 0; i < 256; i++)
        kui_post(app, T_ONCE, 0);
    CHECK(kui_post(app, T_ONCE, 0) == -ENOSPC && kui_post(app, 0, 0) == -EINVAL, "a full queue");
    int ticks = 1;
    while (kui_app_tick(app, 2000) == 0 && ticks < 10)   /* 64 a tick (K524) */
        ticks++;
    CHECK(ticks == 4, "a full queue takes 4 ticks (%d)", ticks);

    /* undo: steps, the redo list, who did it, the limit */
    kui_ui *ui = kui_app_ui(app);
    kui_app_frame(app, 300, 100);
    kui_id set = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("set"));
    s.value = 0;
    CHECK(kui_undoable(app) == -EINVAL, "kui_undoable outside update");
    kui_act(ui, set, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 9);
    kui_app_event(app, &app_none);
    struct kui_undo_info info;
    CHECK(s.value == 1 && kui_undo_peek(app, false, &info) && info.source == KUI_SOURCE_AGENT &&
          info.agent == 9 && info.msg == T_SET && info.element == set, "an agent's step");
    struct kui_event ctrl_z = { .size = sizeof ctrl_z, .kind = KUI_EV_KEY_DOWN, .key = 'z',
                                .modifiers = KUI_MOD_CTRL };
    CHECK((kui_app_event(app, &ctrl_z) & KUI_HANDLED) && s.value == 0 &&
          kui_undo_peek(app, true, &info), "Ctrl+Z");
    struct kui_event ctrl_y = ctrl_z;
    ctrl_y.key = 'y';
    CHECK((kui_app_event(app, &ctrl_y) & KUI_HANDLED) && s.value == 1, "Ctrl+Y");
    kui_undo(app);
    kui_app_frame(app, 300, 100);
    kui_act(ui, set, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    kui_app_event(app, &app_none);
    CHECK(!kui_undo_peek(app, true, &info) && kui_redo(app) == -ENOENT,
          "a new step clears the redo list");
    for (int i = 0; i < 150; i++) {
        kui_app_frame(app, 300, 100);
        kui_act(ui, set, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        kui_app_event(app, &app_none);
    }
    int undone = 0;
    while (kui_undo(app) == 0)
        undone++;
    CHECK(undone == 100 && s.value == 51, "the oldest steps go: %d undone, value %d", undone,
          (int)s.value);
    CHECK(kui_post(app, T_UNDO_IN_UPDATE, 0) == 0, "post");
    kui_redo(app);
    kui_app_tick(app, 2000);
    CHECK(s.undo_in_update == -EINVAL, "an Undo button's message is no step itself");

    /* closing: close_msg, then quitting */
    kui_app_close(app);
    int code = -1;
    CHECK(s.closes == 1 && !kui_app_done(app, &code), "the window's X asks the app");
    kui_quit(app, 7);
    kui_quit(app, 8);
    CHECK(kui_app_done(app, &code) && code == 7, "quit with the first code");
    kui_app_destroy(app);

    /* typing is one step; Ctrl+Z in a text box takes it back */
    static struct todo td;
    todo_start(&td);
    struct kui_app_def tdef = { .size = sizeof tdef, .state = &td, .state_size = sizeof td,
                                .view = todo_view, .update = todo_update };
    CHECK(kui_app_create(&tdef, &app) == 0, "the to-do app");
    ui = kui_app_ui(app);
    kui_app_frame(app, 480, 360);
    kui_act(ui, EXAMPLE_ID("todo", "entry", "draft"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    type_into(app, "milk");
    CHECK(strcmp(td.draft, "milk") == 0, "typed: %s", td.draft);
    kui_app_event(app, &ctrl_z);
    kui_app_frame(app, 480, 360);
    CHECK(td.draft[0] == '\0' && kui_undo(app) == -ENOENT, "the typing undone in one step: %s",
          td.draft);
    /* Enter adds it; a double-click on the item ticks it off */
    type_into(app, "tea");
    struct kui_event enter = { .size = sizeof enter, .kind = KUI_EV_KEY_DOWN,
                               .key = KUI_KEY_ENTER };
    kui_app_event(app, &enter);
    kui_app_frame(app, 480, 360);
    CHECK(td.count == 1 && strcmp(td.items[0].text, "tea") == 0, "Enter added it");
    struct gfx_rect ir = rect_of(ui, kui_child_id(EXAMPLE_ID("todo", "items"),
                                                  kui_key_n("item", 0)));
    int32_t x = ir.x + ir.w / 2, y = ir.y + ir.h / 2;
    for (int press = 0; press < 2; press++) {
        struct kui_event d = { .size = sizeof d, .kind = KUI_EV_POINTER_DOWN, .x = x, .y = y,
                               .button = 1, .time_ms = 5000 + (uint64_t)press * 200 };
        kui_app_event(app, &d);
        d.kind = KUI_EV_POINTER_UP;
        kui_app_event(app, &d);
        kui_app_frame(app, 480, 360);
    }
    CHECK(td.items[0].done, "a double-click on an item");
    /* too slow: two clicks, no double */
    for (int press = 0; press < 2; press++) {
        struct kui_event d = { .size = sizeof d, .kind = KUI_EV_POINTER_DOWN, .x = x, .y = y,
                               .button = 1, .time_ms = 9000 + (uint64_t)press * 600 };
        kui_app_event(app, &d);
        d.kind = KUI_EV_POINTER_UP;
        kui_app_event(app, &d);
        kui_app_frame(app, 480, 360);
    }
    CHECK(td.items[0].done, "two slow clicks toggled it");
    kui_app_destroy(app);
}

/* The caret blinks while a text box has the keys, then rests; spinners
 * turn; the pointer's shape follows what is under it; a double-click in
 * a text box chooses a word. */

/* K524: a tick takes at most 64 posts and asks to come back at once for
 * the rest, so timers still run on a tick while posts keep coming.
 * K525: the app's clock only moves forward, from events as from ticks. */
static void test_app_fairness(void)
{
    static struct tstate s;
    memset(&s, 0, sizeof s);
    s.in_order = true;
    struct kui_app_def def = { .size = sizeof def, .state = &s, .state_size = sizeof s,
                               .view = t_view, .update = t_update, .close_msg = T_CLOSE };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "kui_app_create");
    kui_app_frame(app, 200, 100);
    kui_app_tick(app, 1000);
    for (int i = 1; i <= 200; i++)
        CHECK(kui_post(app, T_POST, i) == 0, "post %d", i);
    int timer = kui_timer_start(app, T_ONCE, 10, false);
    CHECK(timer > 0, "a timer");
    CHECK(kui_app_tick(app, 1010) == 0, "posts left: come back at once");
    CHECK(s.posts[0] == 64 && s.once == 1, "first tick: 64 posts (%d) and the due timer (%d)",
          (int)s.posts[0], (int)s.once);
    kui_app_tick(app, 1011);
    kui_app_tick(app, 1012);
    CHECK(s.posts[0] == 192, "three ticks: 192 posts (%d)", (int)s.posts[0]);
    CHECK(kui_app_tick(app, 1013) == UINT32_MAX && s.posts[0] == 200 && s.in_order,
          "the last 8, in order, then nothing to wait for (%d)", (int)s.posts[0]);

    /* the clock: an event from the past doesn't move a timer's deadline */
    timer = kui_timer_start(app, T_REPEAT, 100, false);
    CHECK(timer > 0, "a second timer");             /* due at 1113 */
    struct kui_event old = { .size = sizeof old, .kind = KUI_EV_POINTER_MOVE, .x = 5, .y = 5,
                             .time_ms = 500 };
    kui_app_event(app, &old);
    CHECK(kui_timer_stop(app, timer), "stop it");
    timer = kui_timer_start(app, T_REPEAT, 100, false);  /* from now: 1113 still */
    CHECK(kui_app_tick(app, 1112) == 1 && s.repeat == 0,
          "the clock went back with an old event (%d)", (int)s.repeat);
    kui_app_tick(app, 1113);
    CHECK(s.repeat == 1, "the timer at its time");
    kui_app_destroy(app);
}


/* TK8a: the task helper - work on a worker thread, its result back to
 * update as a message; cancelling; the limit; destroy waits for workers. */
enum { TASK_DONE = 40, TASK_PROGRESS };
struct task_state {
    int     done, progress;
    int64_t value;
    int64_t id;
    uint32_t what;
};
struct task_data {
    kui_app *app;
    int64_t  answer;
    volatile int gate;                  /* the work waits while 0            */
    volatile int started;
    bool     wait_for_cancel, post;
};

static void task_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_text(ui, "tasks");
}

static void task_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app;
    (void)user;
    struct task_state *s = state;
    if (m->msg == TASK_DONE) {
        s->done++;
        s->value = m->value;
        s->id = m->last;
        s->what = m->what;
    } else if (m->msg == TASK_PROGRESS) {
        s->progress++;
    }
}

static int64_t task_work(void *data, const kui_task *task)
{
    struct task_data *d = data;
    __atomic_store_n(&d->started, 1, __ATOMIC_RELEASE);
    if (d->post)
        kui_post(d->app, TASK_PROGRESS, 1);
    while (!__atomic_load_n(&d->gate, __ATOMIC_ACQUIRE)) {
        if (d->wait_for_cancel && kui_task_cancelled(task))
            return -ECANCELED;
        sched_yield();
    }
    return d->answer;
}

/* Tick until n task messages came (or about 5 s went by). */
static void task_wait(kui_app *app, const struct task_state *s, int n)
{
    for (int i = 0; i < 50000 && s->done < n; i++) {
        kui_app_tick(app, 1000);
        if (s->done < n)
            sched_yield();
    }
}

static void test_tasks(void)
{
    static struct task_state s;
    memset(&s, 0, sizeof s);
    struct kui_app_def def = { .size = sizeof def, .state = &s, .state_size = sizeof s,
                               .view = task_view, .update = task_update };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "kui_app_create");
    kui_app_frame(app, 100, 50);
    struct task_data one = { .app = app, .answer = 42, .gate = 1, .post = true };
    CHECK(kui_task_start(app, 0, task_work, &one) == -EINVAL &&
          kui_task_start(app, TASK_DONE, NULL, &one) == -EINVAL, "bad tasks");
    int id = kui_task_start(app, TASK_DONE, task_work, &one);
    CHECK(id > 0, "a task: %d", id);
    task_wait(app, &s, 1);
    CHECK(s.done == 1 && s.value == 42 && s.id == id && s.what == KUI_WHAT_TASK &&
          s.progress == 1, "its message: done %d value %lld id %lld what %u, progress %d",
          s.done, (long long)s.value, (long long)s.id, s.what, s.progress);
    CHECK(kui_tasks_running(app) == 0, "its slot freed");
    CHECK(kui_task_cancel(app, id) == -ENOENT && kui_task_cancel(app, 999) == -ENOENT,
          "cancelling a task that is no more");

    /* cancelled: the work sees it and returns; its message still comes */
    struct task_data waits = { .app = app, .answer = 7, .wait_for_cancel = true };
    id = kui_task_start(app, TASK_DONE, task_work, &waits);
    while (!__atomic_load_n(&waits.started, __ATOMIC_ACQUIRE))
        sched_yield();
    CHECK(kui_task_cancel(app, id) == 0, "cancel");
    task_wait(app, &s, 2);
    CHECK(s.done == 2 && s.value == -ECANCELED && s.id == id, "a cancelled task's message");

    /* returned but not yet delivered: no longer cancellable */
    struct task_data quick = { .app = app, .answer = 5, .gate = 1 };
    id = kui_task_start(app, TASK_DONE, task_work, &quick);
    for (int i = 0; i < 50000 && kui_task_cancel(app, id) == 0; i++)
        sched_yield();
    CHECK(kui_task_cancel(app, id) == -ENOENT && kui_tasks_running(app) == 1,
          "returned, waiting for the tick");
    task_wait(app, &s, 3);
    CHECK(s.done == 3 && s.value == 5, "and then delivered");

    /* the limit: 16 at once; ids differ */
    static struct task_data many[KUI_MAX_TASKS];
    int ids[KUI_MAX_TASKS];
    for (int i = 0; i < KUI_MAX_TASKS; i++) {
        many[i] = (struct task_data){ .app = app, .answer = i };
        ids[i] = kui_task_start(app, TASK_DONE, task_work, &many[i]);
        CHECK(ids[i] > 0, "task %d: %d", i, ids[i]);
        for (int j = 0; j < i; j++)
            CHECK(ids[i] != ids[j], "two tasks with one id");
    }
    struct task_data extra = { .app = app, .gate = 1 };
    CHECK(kui_task_start(app, TASK_DONE, task_work, &extra) == -E2BIG, "a 17th refused");
    for (int i = 0; i < KUI_MAX_TASKS; i++)
        __atomic_store_n(&many[i].gate, 1, __ATOMIC_RELEASE);
    task_wait(app, &s, 3 + KUI_MAX_TASKS);
    CHECK(s.done == 3 + KUI_MAX_TASKS && kui_tasks_running(app) == 0, "all 16 delivered (%d)",
          s.done - 3);

    /* destroy with workers still running: each asked to stop and waited for
     * (the data is freed right after: ASan sees any worker left) */
    struct task_data *left = calloc(3, sizeof *left);
    CHECK(left != NULL, "memory");
    for (int i = 0; left != NULL && i < 3; i++) {
        left[i] = (struct task_data){ .app = app, .wait_for_cancel = true };
        CHECK(kui_task_start(app, TASK_DONE, task_work, &left[i]) > 0, "a last task");
    }
    int before = s.done;
    kui_app_destroy(app);
    CHECK(s.done == before, "no messages after destroy");
    free(left);
}


/* TK8a: agents in a window - the switch (on, paused, off), person-only
 * elements and what is inside them, the refusal's words, the watcher of
 * every agent action, the meaning tree saying all of it; and a task
 * started for an agent's message is the agent's. */
enum { AG_SEND = 50, AG_WIPE, AG_NAME, AG_LOADED };
struct agent_seen { int calls; struct kui_agent_act last; char refusal[96]; };

static void agent_watch(void *user, const struct kui_agent_act *a)
{
    struct agent_seen *seen = user;
    seen->calls++;
    seen->last = *a;
    snprintf(seen->refusal, sizeof seen->refusal, "%s", a->refusal);
}

static void agent_frame(kui_ui *ui)
{
    kui_begin(ui, 400, 300);
    kui_column(ui, KUI_KEY("root")) {
        kui_button(ui, "Send", KUI_KEY("send"), .msg = AG_SEND);
        kui_field(ui, "", KUI_KEY("name"), .name = "Name", .msg = AG_NAME);
        kui_password(ui, "", KUI_KEY("pw"), .name = "Password", .msg = AG_NAME);
        kui_column(ui, KUI_KEY("danger"), .flags = KUI_PERSON_ONLY) {
            kui_button(ui, "Wipe", KUI_KEY("wipe"), .msg = AG_WIPE);
        }
    }
    CHECK(kui_end(ui) == 0, "agent frame");
}

static void agent_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_button(ui, "Load", KUI_KEY("load"), .msg = AG_SEND);
}

static int64_t agent_work(void *data, const kui_task *task)
{
    (void)data;
    (void)task;
    return 3;
}

static void agent_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct kui_msg *last = state;
    if (m->msg == AG_SEND)
        CHECK(kui_task_start(app, AG_LOADED, agent_work, NULL) > 0, "task for an agent");
    if (m->msg == AG_LOADED)
        *last = *m;
}

static void test_agents(void)
{
    kui_ui *ui = new_ui();
    struct agent_seen seen = { 0 };
    kui_set_agent_watch(ui, agent_watch, &seen);
    agent_frame(ui);
    kui_id send = find_by_name(ui, "button", "Send");
    kui_id wipe = find_by_name(ui, "button", "Wipe");
    kui_id name = find_by_name(ui, "textbox", "Name");
    kui_id pw = find_by_name(ui, "password", "Password");
    CHECK(send && wipe && name && pw, "the elements");
    if (!(send && wipe && name && pw)) {
        static char dump[1 << 14];
        kui_meaning(ui, dump, sizeof dump);
        fprintf(stderr, "%s", dump);
    }
    struct kui_msg m;

    /* on: an agent's press is done; its words are "" and the watcher saw it */
    CHECK(kui_act(ui, send, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 9) == 0 && kui_refusal(ui)[0] == 0,
          "agent press: %s", kui_refusal(ui));
    CHECK(kui_message(ui, &m) && m.source == KUI_SOURCE_AGENT && m.agent == 9, "its message");
    CHECK(seen.calls == 1 && seen.last.agent == 9 && seen.last.element == send &&
          seen.last.kind == KUI_AGENT_ACT && seen.last.action == KUI_ACT_PRESS &&
          seen.last.result == 0 && seen.last.size == sizeof seen.last, "watched: %d", seen.calls);

    /* person-only, by the container around it: refused for agents only */
    CHECK(kui_act(ui, wipe, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 9) == -EACCES &&
          strcmp(kui_refusal(ui), "the element is for the person only") == 0,
          "person-only: %s", kui_refusal(ui));
    CHECK(!kui_message(ui, &m), "no message from a refused press");
    CHECK(seen.calls == 2 && seen.last.result == -EACCES &&
          strcmp(seen.refusal, "the element is for the person only") == 0, "refusal watched");
    CHECK(kui_act(ui, wipe, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0 &&
          kui_message(ui, &m) && m.msg == AG_WIPE, "the person can");
    CHECK(seen.calls == 2, "the person's action isn't an agent's");

    /* typing: the length is told, never the text; a password never */
    CHECK(kui_act_text(ui, name, "Ada", 3, KUI_SOURCE_AGENT, 9) == 0 &&
          seen.last.kind == KUI_AGENT_ACT_TEXT && seen.last.value == 3, "typed, length watched");
    while (kui_message(ui, &m)) {
    }
    CHECK(kui_act_text(ui, pw, "x", 1, KUI_SOURCE_AGENT, 9) == -EPERM &&
          strcmp(kui_refusal(ui), "a password box takes only the person's own typing") == 0,
          "password: %s", kui_refusal(ui));

    /* the rules every source has get words too */
    CHECK(kui_act(ui, 12345, KUI_ACT_PRESS, KUI_SOURCE_PROGRAM, 0) == -ENOENT &&
          strcmp(kui_refusal(ui), "no such element in the window now") == 0, "not there");
    CHECK(kui_act_value(ui, send, 1, KUI_SOURCE_AGENT, 9) == -ENOSYS &&
          strcmp(kui_refusal(ui), "the element has no such action") == 0 &&
          seen.last.kind == KUI_AGENT_ACT_VALUE, "no such action");

    /* paused, then off: every agent action refused, the person's not */
    CHECK(kui_set_agents(ui, 7) == -EINVAL, "a bad switch");
    CHECK(kui_set_agents(ui, KUI_AGENTS_PAUSED) == 0 && kui_agents(ui) == KUI_AGENTS_PAUSED,
          "paused");
    CHECK(kui_act(ui, send, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 9) == -EAGAIN &&
          strcmp(kui_refusal(ui), "agents are paused in this window") == 0, "paused refused");
    CHECK(kui_act_choose(ui, send, KUI_WHAT_PRESS, 0, 0, KUI_SOURCE_AGENT, 9) == -EAGAIN &&
          seen.last.kind == KUI_AGENT_ACT_CHOOSE, "paused, choosing too");
    CHECK(kui_act(ui, send, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0, "the person, paused");
    while (kui_message(ui, &m)) {
    }
    static char text[1 << 14];
    agent_frame(ui);
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "agents=paused\n") != NULL, "the meaning tree says paused");
    CHECK(kui_set_agents(ui, KUI_AGENTS_OFF) == 0, "off");
    CHECK(kui_act(ui, send, KUI_ACT_FOCUS, KUI_SOURCE_AGENT, 9) == -EACCES &&
          strcmp(kui_refusal(ui), "agents are off in this window") == 0, "off refused");
    CHECK(kui_set_agents(ui, KUI_AGENTS_ON) == 0, "on again");
    /* K539: a program running as root - no agent acts in its window,
     * whatever the switch says; the person still does. */
    {
        kui__test_as_root = true;
        kui_ui *root_ui = NULL;
        CHECK(kui_create(NULL, &root_ui) == 0, "a root program's ui");
        if (root_ui != NULL) {
            /* headless (a self-test, a picture): the program's own, as made */
            agent_frame(root_ui);
            CHECK(kui_act(root_ui, send, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 9) != -EACCES ||
                      strcmp(kui_refusal(root_ui),
                             "agents never act in a window of a program running as root") != 0,
                  "headless: not the root rule");
            kui__on_screen(root_ui);    /* the runner shows it */
            agent_frame(root_ui);
            kui_id root_send = send;
            CHECK(kui_set_agents(root_ui, KUI_AGENTS_ON) == 0, "its switch on");
            CHECK(kui_act(root_ui, root_send, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 9) == -EACCES &&
                  strcmp(kui_refusal(root_ui),
                         "agents never act in a window of a program running as root") == 0,
                  "an agent in a root program's window: refused (%s)", kui_refusal(root_ui));
            CHECK(kui_act_text(root_ui, root_send, "x", 1, KUI_SOURCE_AGENT, 9) == -EACCES,
                  "nor typing");
            CHECK(kui_act(root_ui, root_send, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0,
                  "the person presses it");
            static char root_text[1 << 14];
            agent_frame(root_ui);
            kui_meaning(root_ui, root_text, sizeof root_text);
            CHECK(strstr(root_text, "agents=off\n") != NULL, "its meaning tree says off");
            kui_destroy(root_ui);
        }
        kui__test_as_root = false;
    }
    agent_frame(ui);
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "agents=on\n") != NULL, "on");
    /* the person-only column and the button in it say so; Send doesn't */
    int marked = 0;
    for (const char *line = text; (line = strstr(line, " for=person")) != NULL; line++)
        marked++;
    CHECK(marked == 2, "for=person on %d lines", marked);
    kui_set_agent_watch(ui, NULL, NULL);
    int calls = seen.calls;
    kui_act(ui, send, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 9);
    CHECK(seen.calls == calls, "no watcher: none called");
    kui_destroy(ui);

    /* a task update starts for an agent's press is the agent's */
    static struct kui_msg loaded;
    memset(&loaded, 0, sizeof loaded);
    struct kui_app_def def = { .size = sizeof def, .state = &loaded, .state_size = sizeof loaded,
                               .view = agent_view, .update = agent_update };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "app");
    kui_app_frame(app, 200, 80);
    kui_id load = find_by_name(kui_app_ui(app), "button", "Load");
    CHECK(kui_act(kui_app_ui(app), load, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 4) == 0, "agent load");
    for (int i = 0; i < 50000 && loaded.msg == 0; i++) {
        kui_app_tick(app, 1000);
        if (loaded.msg == 0)
            sched_yield();
    }
    CHECK(loaded.msg == AG_LOADED && loaded.source == KUI_SOURCE_AGENT && loaded.agent == 4 &&
          loaded.value == 3, "the task's message: source %u agent %u", loaded.source,
          loaded.agent);
    kui_app_destroy(app);
}

/* An agent reaches no more than the person: nothing behind an open dialog
 * (modal), nothing in the window behind an open menu, but what is in the
 * pop-up on top (and a submenu's parent menu, which the pointer reaches
 * too). The person's own actions are not held back here. */
static void behind_frame(kui_ui *ui, int open)
{
    kui_begin(ui, 400, 300);
    kui_column(ui, KUI_KEY("root")) {
        kui_button(ui, "Paste", KUI_KEY("paste"), .msg = 61);
        kui_field(ui, "", KUI_KEY("where"), .name = "Where", .msg = 62);
    }
    if (open == 1) {
        kui_dialog_open(ui, KUI_P(KUI_KEY("dlg"), .msg = 63), "Sure?");
        kui_button(ui, "OK", KUI_KEY("ok"), .msg = 64);
        kui_close(ui);
    } else if (open == 2) {
        kui_menu(ui, KUI_KEY("m"), .msg = 65) {
            kui_menu_item(ui, "Item", KUI_KEY("i"), .msg = 66);
            kui_menu_item(ui, "More", KUI_KEY("more"), .msg = 67,
                          .variant = KUI_MENU_ITEM_SUBMENU, .checked = true);
        }
        kui_id more = kui_child_id(kui_child_id(root_id(), kui_key("m")), kui_key("more"));
        kui_menu(ui, KUI_KEY("sub"), .anchor = more, .placement = KUI_PLACE_RIGHT, .msg = 68)
            kui_menu_item(ui, "Sub", KUI_KEY("s"), .msg = 69);
    }
    CHECK(kui_end(ui) == 0, "behind frame %d", open);
}

static void test_agents_behind_layers(void)
{
    kui_ui *ui = new_ui();
    struct kui_msg m;
    kui_id paste = kui_child_id(kui_child_id(root_id(), kui_key("root")), kui_key("paste"));
    kui_id where = kui_child_id(kui_child_id(root_id(), kui_key("root")), kui_key("where"));
    behind_frame(ui, 0);
    CHECK(kui_act(ui, paste, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == 0, "nothing open: reached");
    while (kui_message(ui, &m)) {
    }
    behind_frame(ui, 1);
    CHECK(kui_act(ui, paste, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == -EACCES &&
          strstr(kui_refusal(ui), "behind an open dialog") != NULL,
          "behind a dialog: %s", kui_refusal(ui));
    CHECK(kui_act_text(ui, where, "/x", 2, KUI_SOURCE_AGENT, 3) == -EACCES &&
          kui_act(ui, where, KUI_ACT_FOCUS, KUI_SOURCE_AGENT, 3) == -EACCES,
          "no typing or focus behind it either");
    CHECK(!kui_message(ui, &m), "no message from what was refused");
    kui_id ok = kui_child_id(kui_child_id(root_id(), kui_key("dlg")), kui_key("ok"));
    CHECK(kui_act(ui, ok, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == 0, "the dialog's own button");
    CHECK(kui_act(ui, paste, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0,
          "kui_act for the person isn't held back");
    while (kui_message(ui, &m)) {
    }
    behind_frame(ui, 2);
    kui_id item = kui_child_id(kui_child_id(root_id(), kui_key("m")), kui_key("i"));
    kui_id sub = kui_child_id(kui_child_id(root_id(), kui_key("sub")), kui_key("s"));
    CHECK(kui_act(ui, paste, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == -EACCES,
          "behind a menu: %s", kui_refusal(ui));
    CHECK(kui_act(ui, sub, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == 0 &&
          kui_act(ui, item, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == 0,
          "the submenu and its parent menu: %s", kui_refusal(ui));
    while (kui_message(ui, &m)) {
    }
    behind_frame(ui, 0);
    CHECK(kui_act(ui, paste, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == 0, "closed: reached again");
    kui_destroy(ui);
}

static void test_time(void)
{
    kui_ui *ui = new_ui();
    struct canvas inc;
    canvas_init(&inc, 400, 120);
    kui_begin(ui, 400, 120);
    kui_row(ui, KUI_KEY("r"), .pad = KUI_EDGES(10), .gap = 8) {
        kui_field(ui, "the quick fox", KUI_KEY("f"), .msg = 1);
        kui_spinner(ui, KUI_KEY("busy"));
        kui_splitter(ui, KUI_KEY("s"), .value = 10, .msg = 2);
    }
    CHECK(kui_end(ui) == 0, "a time frame");
    check_incremental(ui, &inc, "time");
    kui_id root = kui_child_id(0, kui_key("kui-root"));
    kui_id f = kui_child_id(kui_child_id(root, kui_key("r")), kui_key("f"));
    /* the spinner wants frames and turns with time */
    CHECK(kui_tick(ui, 1000) == 16, "a spinner's pace");
    check_incremental(ui, &inc, "a spinner turned");
    kui_tick(ui, 1250);
    CHECK(!gfx_damage_empty(kui_damage(ui)), "the spinner turned");
    check_incremental(ui, &inc, "the spinner a quarter on");
    /* the caret: on, off at 530 ms, on at 1060, still after 10 s */
    struct gfx_rect fr = rect_of(ui, f);
    pointer(ui, KUI_EV_POINTER_MOVE, fr.x + 20, fr.y + 10);
    CHECK(kui_cursor(ui) == KUI_CURSOR_TEXT, "over a text box: %d", (int)kui_cursor(ui));
    struct kui_event press = { .size = sizeof press, .kind = KUI_EV_POINTER_DOWN, .button = 1,
                               .x = fr.x + 20, .y = fr.y + 10, .time_ms = 2000 };
    kui_event(ui, &press);
    press.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &press);
    check_incremental(ui, &inc, "the box has the keys");
    kui_tick(ui, 2000);
    kui_tick(ui, 2400);
    check_incremental(ui, &inc, "caret on");
    kui_tick(ui, 2600);
    CHECK(!gfx_damage_empty(kui_damage(ui)), "the caret went off");
    check_incremental(ui, &inc, "caret off");
    kui_tick(ui, 3100);
    CHECK(!gfx_damage_empty(kui_damage(ui)), "the caret came back");
    check_incremental(ui, &inc, "caret on again");
    struct kui_event typed = { .size = sizeof typed, .kind = KUI_EV_KEY_DOWN, .key = KUI_KEY_END,
                               .time_ms = 3300 };
    kui_event(ui, &typed);
    check_incremental(ui, &inc, "a key");
    kui_tick(ui, 3300);
    kui_tick(ui, 3300 + 10000 + 600);
    check_incremental(ui, &inc, "resting");
    /* without the spinner, a resting caret asks for no time */
    kui_begin(ui, 400, 120);
    kui_row(ui, KUI_KEY("r"), .pad = KUI_EDGES(10), .gap = 8) {
        kui_field(ui, "the quick fox", KUI_KEY("f"), .msg = 1);
        kui_splitter(ui, KUI_KEY("s"), .value = 10, .msg = 2);
    }
    CHECK(kui_end(ui) == 0, "without the spinner");
    CHECK(kui_tick(ui, 3300 + 11000) == UINT32_MAX, "an idle caret wakes no one");
    check_incremental(ui, &inc, "idle");
    /* a double-click chooses the word under the pointer */
    for (int k = 0; k < 2; k++) {
        struct kui_event d = { .size = sizeof d, .kind = KUI_EV_POINTER_DOWN, .button = 1,
                               .x = fr.x + 60, .y = fr.y + 10,
                               .time_ms = 20000 + (uint64_t)k * 100 };
        kui_event(ui, &d);
        d.kind = KUI_EV_POINTER_UP;
        kui_event(ui, &d);
    }
    struct kui_msg m;
    while (kui_message(ui, &m))
        ;
    typed = (struct kui_event){ .size = sizeof typed, .kind = KUI_EV_TEXT, .text = "slow",
                                .text_len = 4 };
    CHECK((kui_event(ui, &typed) & KUI_MESSAGE) &&
          text_msg(ui, f, "the slow fox", KUI_EDIT_CHANGED), "a double-click chose a word");
    struct gfx_rect sr = rect_of(ui, kui_child_id(kui_child_id(root, kui_key("r")), kui_key("s")));
    pointer(ui, KUI_EV_POINTER_MOVE, sr.x + 4, sr.y + 10);
    CHECK(kui_cursor(ui) == KUI_CURSOR_RESIZE_LR, "over a splitter");
    pointer(ui, KUI_EV_POINTER_MOVE, 399, 119);
    CHECK(kui_cursor(ui) == KUI_CURSOR_ARROW, "over nothing");
    free(inc.pixels);
    kui_destroy(ui);
}

static void test_style_refusals(void)
{
    kui_ui *ui = new_ui();
    struct kui_setter ok = KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_CARD);
    struct kui_setter bad_token = KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_COLOR_COUNT);
    struct kui_setter bad_kind = KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_TOKEN, KUI_C_CARD);
    struct kui_setter bad_state = KUI_SET_TOKEN(0x8000, KUI_PR_BACKGROUND, KUI_C_CARD);
    struct kui_setter big = KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 513);
    CHECK(kui_class_add(ui, "a", &ok, 1) == 0, "a good class refused");
    CHECK(kui_class_add(ui, "a", &ok, 1) == -EEXIST, "a class twice");
    CHECK(kui_class_add(ui, "", &ok, 1) == -EINVAL, "an empty name");
    CHECK(kui_class_add(ui, "has space", &ok, 1) == -EINVAL, "a name with a space");
    CHECK(kui_class_add(ui, "0123456789012345678901234567890123", &ok, 1) == -EINVAL,
          "a long name");
    CHECK(kui_class_add(ui, "b", &bad_token, 1) == -EINVAL, "a token out of range");
    CHECK(kui_class_add(ui, "b", &bad_kind, 1) == -EINVAL, "a colour for the radius");
    CHECK(kui_class_add(ui, "b", &bad_state, 1) == -EINVAL, "an unknown state");
    CHECK(kui_class_add(ui, "b", &big, 1) == -EINVAL, "a radius out of range");
    CHECK(kui_class_add(ui, "b", NULL, 1) == -EINVAL, "NULL setters");
    CHECK(kui_class_add(ui, "b", &ok, KUI_CLASS_SETTERS + 1) == -EINVAL, "too many setters");
    char name[16];
    int added = 1;
    for (int i = 0; i < KUI_MAX_CLASSES + 5; i++) {
        snprintf(name, sizeof name, "c%d", i);
        if (kui_class_add(ui, name, &ok, 1) == 0)
            added++;
    }
    CHECK(added == KUI_MAX_CLASSES, "classes kept: %d", added);
    CHECK(kui_class_add(ui, "more", &ok, 1) == -E2BIG, "past the class limit");

    /* templates that aren't trees, or use what they may not */
    struct kui_part parts[3] = {
        { .kind = KUI_STACK, .depth = 0, .props = { .size = sizeof(struct kui_props) } },
        { .kind = KUI_TEXT, .depth = 1, .props = { .size = sizeof(struct kui_props) } },
        { .kind = KUI_MARK, .depth = 2, .props = { .size = sizeof(struct kui_props) } },
    };
    struct kui_template t = { .size = sizeof t, .name = "t", .parts = parts, .part_count = 2 };
    uint32_t id = 0;
    CHECK(kui_template_add(ui, &t, &id) == 0 && id == 1, "a good template refused");
    t.part_count = 3;                   /* a mark inside a text */
    CHECK(kui_template_add(ui, &t, &id) == -EINVAL, "a part inside a text");
    parts[2].depth = 3;
    CHECK(kui_template_add(ui, &t, &id) == -EINVAL, "a depth skipped");
    t.part_count = 1;
    parts[0].depth = 1;
    CHECK(kui_template_add(ui, &t, &id) == -EINVAL, "a root at depth 1");
    parts[0].depth = 0;
    parts[0].kind = KUI_BUTTON;
    CHECK(kui_template_add(ui, &t, &id) == -EINVAL, "a control inside a template");
    parts[0].kind = KUI_STACK;
    parts[0].props.size = 8;
    CHECK(kui_template_add(ui, &t, &id) == -EINVAL, "short properties");
    parts[0].props.size = sizeof(struct kui_props);
    parts[0].setters = &bad_token;
    parts[0].setter_count = 1;
    CHECK(kui_template_add(ui, &t, &id) == -EINVAL, "a bad setter in a part");
    parts[0].setter_count = 0;
    parts[0].bind = 1u << 20;
    CHECK(kui_template_add(ui, &t, &id) == -EINVAL, "an unknown bound property");
    parts[0].bind = 0;
    t.part_count = KUI_TEMPLATE_PARTS + 1;
    CHECK(kui_template_add(ui, &t, &id) == -EINVAL, "too many parts");
    t.part_count = 0;
    CHECK(kui_template_add(ui, &t, &id) == -EINVAL, "no parts");
    CHECK(kui_template_add(ui, NULL, &id) == -EINVAL, "NULL template");

    /* an unknown class or template id is reported, and the element drawn */
    struct kui_setter bad[2] = { ok, bad_token };
    kui_begin(ui, 200, 100);
    kui_button(ui, "x", KUI_KEY("x"), .classes = "a nope");
    CHECK(kui_end(ui) == -ENOENT, "an unknown class");
    kui_begin(ui, 200, 100);
    kui_button(ui, "x", KUI_KEY("x"), .template_id = 99);
    CHECK(kui_end(ui) == -ENOENT, "an unknown template");
    kui_begin(ui, 200, 100);
    kui_button(ui, "x", KUI_KEY("x"), .setters = bad, .setter_count = 2);
    CHECK(kui_end(ui) == -EINVAL, "a bad element setter");
    kui_begin(ui, 200, 100);
    kui_button(ui, "x", KUI_KEY("x"), .classes = "a a a a a");
    CHECK(kui_end(ui) == -E2BIG, "too many classes on one element");
    kui_destroy(ui);
}


/* ------------------------------------------------------------- TK3c -- */

/* A window with what TK3c adds: a menu bar with access keys, a menu and a
 * submenu, a list where several are chosen, buttons with tooltips and
 * shortcuts, commands, a breadcrumb that takes Ctrl+L, a text box. */
enum { C_FILE = 1, C_EDIT, C_HELP, C_OPEN, C_SAVE, C_SAVE_AS, C_RECENT, C_MENU_CLOSE,
       C_SUB_CLOSE, C_LIST, C_RELOAD, C_PRINT, C_CRUMB, C_PATH, C_TYPED, C_DLG_OK,
       C_DLG_CLOSE, C_QUIT };
struct c_state {
    int  open_menu;                     /* 0, C_FILE, C_EDIT, C_HELP */
    bool recent_open;
    bool chosen[10];
    int  current;
    bool dialog;
    bool print_disabled;
    char text[32];
};

static void c_view(kui_ui *ui, const struct c_state *st)
{
    kui_column(ui, KUI_KEY("w"), .width = KUI_GROW, .height = KUI_GROW, .gap = 6) {
        kui_command(ui, KUI_KEY("quit"), .name = "Quit", .msg = C_QUIT, .value = 9,
                    .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'q'));
        kui_command(ui, KUI_KEY("print"), .name = "Print", .msg = C_PRINT,
                    .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'p'),
                    .flags = st->print_disabled ? KUI_DISABLED : 0);
        kui_menubar(ui, KUI_KEY("bar")) {
            kui_menu_title(ui, "&File", KUI_KEY("file"), .msg = C_FILE,
                           .checked = st->open_menu == C_FILE);
            kui_menu_title(ui, "&Edit", KUI_KEY("edit"), .msg = C_EDIT,
                           .checked = st->open_menu == C_EDIT);
            kui_menu_title(ui, "He&lp", KUI_KEY("help"), .msg = C_HELP,
                           .checked = st->open_menu == C_HELP);
        }
        kui_row(ui, KUI_KEY("tools"), .gap = 8) {
            kui_button(ui, "Reload", KUI_KEY("reload"), .msg = C_RELOAD,
                       .tooltip = "Read the folder again",
                       .shortcut = KUI_SHORTCUT(0, KUI_KEY_F5));
            kui_button(ui, "Print", KUI_KEY("printb"), .msg = C_PRINT, .tooltip = "Print it",
                       .flags = KUI_DISABLED);
            kui_field(ui, st->text, KUI_KEY("box"), .msg = C_TYPED, .width = KUI_FIXED(120));
        }
        const char *crumbs[] = { "Home", "Pictures" };
        kui_breadcrumb(ui, kui_key("path"), crumbs, 2, C_CRUMB, C_PATH);
        struct kui_range in;
        kui_list(ui, in, KUI_KEY("list"), .width = KUI_GROW, .height = KUI_FIXED(160),
                 .count = 10, .value = st->current, .msg = C_LIST, .flags = KUI_MULTI)
            for (uint32_t i = in.first; i < in.first + in.count; i++)
                kui_item(ui, .value = (int32_t)i, KUI_KEY_N("item", i),
                         .checked = st->chosen[i])
                    kui_textf(ui, KUI_P(0), "Item %u", (unsigned)i);
    }
    if (st->open_menu == C_FILE) {
        kui_id file = kui_child_id(kui_child_id(kui_child_id(root_id(), kui_key("w")),
                                                kui_key("bar")), kui_key("file"));
        kui_menu(ui, KUI_KEY("filemenu"), .anchor = file, .msg = C_MENU_CLOSE) {
            kui_menu_item(ui, "&Open", KUI_KEY("open"), .msg = C_OPEN);
            kui_menu_item(ui, "&Save", KUI_KEY("save"), .msg = C_SAVE, .detail = "Ctrl+S");
            kui_menu_item(ui, "Save &As", KUI_KEY("saveas"), .msg = C_SAVE_AS);
            kui_menu_item(ui, "Recent", KUI_KEY("recent"), .msg = C_RECENT,
                          .variant = KUI_MENU_ITEM_SUBMENU, .checked = st->recent_open);
            kui_menu_item(ui, "Reopen", KUI_KEY("reopen"), .msg = C_OPEN);
        }
        if (st->recent_open) {
            kui_id recent = kui_child_id(kui_child_id(root_id(), kui_key("filemenu")),
                                         kui_key("recent"));
            kui_menu(ui, KUI_KEY("sub"), .anchor = recent, .placement = KUI_PLACE_RIGHT,
                     .msg = C_SUB_CLOSE)
                kui_menu_item(ui, "a.txt", KUI_KEY("a"), .msg = C_OPEN);
        }
    }
    if (st->dialog)
        kui_dialog_open(ui, KUI_P(KUI_KEY("dlg"), .msg = C_DLG_CLOSE), "Sure?");
    if (st->dialog) {
        kui_button(ui, "OK", KUI_KEY("ok"), .msg = C_DLG_OK,
                   .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'k'));
        kui_close(ui);
    }
}

static struct c_state cst;
static int c_frame(kui_ui *ui)
{
    kui_begin(ui, 640, 480);
    c_view(ui, &cst);
    return kui_end(ui);
}

/* The next message (false if none), and the queue emptied after it. */
static bool next_msg(kui_ui *ui, struct kui_msg *m)
{
    memset(m, 0, sizeof *m);
    bool got = kui_message(ui, m);
    struct kui_msg rest;
    while (kui_message(ui, &rest))
        ;
    return got;
}

static void move_to(kui_ui *ui, struct gfx_rect r, uint64_t t)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE, .x = r.x + r.w / 2,
                           .y = r.y + r.h / 2, .time_ms = t };
    kui_event(ui, &e);
}

static void click_with(kui_ui *ui, struct gfx_rect r, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE, .x = r.x + r.w / 2,
                           .y = r.y + r.h / 2, .modifiers = mods };
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_DOWN;
    e.button = 1;
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_UP;
    e.modifiers = 0;                    /* the modifiers when it went down count */
    kui_event(ui, &e);
}

static kui_id c_id(const char *a, const char *b)
{
    kui_id w = kui_child_id(root_id(), kui_key("w"));
    kui_id id = kui_child_id(w, kui_key(a));
    return b != NULL ? kui_child_id(id, kui_key(b)) : id;
}

/* Whether the keys are on an element inside layer `menu`. */
static bool node_in_menu_focus(kui_ui *ui, kui_id menu)
{
    kui_id f = kui_focused(ui);
    for (int i = 0; i < 5; i++) {
        static const char *const keys[] = { "open", "save", "saveas", "recent", "reopen" };
        if (f == kui_child_id(menu, kui_key(keys[i])))
            return true;
    }
    return false;
}

static void c_app_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    c_view(ui, state);
}

static void c_app_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app; (void)state; (void)m; (void)user;
}

static void test_multi(void)
{
    kui_ui *ui = new_ui();
    memset(&cst, 0, sizeof cst);
    CHECK(c_frame(ui) == 0, "the TK3c window");
    kui_id list = c_id("list", NULL);
    struct gfx_rect item[10];
    for (int i = 0; i < 6; i++)
        item[i] = rect_of(ui, kui_child_id(list, kui_key_n("item", (uint64_t)i)));
    struct kui_msg m;
    /* clicks: alone, Ctrl, Shift (from the anchor), Ctrl+Shift */
    click_with(ui, item[2], 0);
    CHECK(next_msg(ui, &m) && m.msg == C_LIST && m.what == KUI_WHAT_PRESS && m.value == 2,
          "a click chooses only it: what %u value %lld", m.what, (long long)m.value);
    click_with(ui, item[4], KUI_MOD_CTRL);
    CHECK(next_msg(ui, &m) && m.what == KUI_WHAT_TOGGLE && m.value == 4, "Ctrl+click toggles");
    click_with(ui, item[1], KUI_MOD_SHIFT);
    CHECK(next_msg(ui, &m) && m.what == KUI_WHAT_RANGE && m.value == 4 && m.last == 1,
          "Shift+click: from the anchor (4) to 1: %lld-%lld", (long long)m.value,
          (long long)m.last);
    click_with(ui, item[5], KUI_MOD_SHIFT | KUI_MOD_CTRL);
    CHECK(next_msg(ui, &m) && m.what == KUI_WHAT_RANGE_ADD && m.value == 4 && m.last == 5,
          "Ctrl+Shift+click adds a range");
    /* keys: the program keeps the current item (2) */
    cst.current = 2;
    c_frame(ui);
    CHECK(kui_act(ui, list, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus the list");
    key(ui, KUI_KEY_DOWN, 0);
    CHECK(next_msg(ui, &m) && m.what == KUI_WHAT_PRESS && m.value == 3, "Down chooses 3");
    cst.current = 3;
    c_frame(ui);
    key(ui, KUI_KEY_DOWN, KUI_MOD_SHIFT);
    CHECK(next_msg(ui, &m) && m.what == KUI_WHAT_RANGE && m.value == 3 && m.last == 4,
          "Shift+Down: 3-4 (%lld-%lld)", (long long)m.value, (long long)m.last);
    key(ui, KUI_KEY_END, KUI_MOD_SHIFT);
    CHECK(next_msg(ui, &m) && m.what == KUI_WHAT_RANGE && m.value == 3 && m.last == 9,
          "Shift+End: the anchor stays");
    key(ui, KUI_KEY_UP, KUI_MOD_CTRL);
    CHECK(next_msg(ui, &m) && m.what == KUI_WHAT_CURRENT && m.value == 2, "Ctrl+Up moves only");
    key(ui, KUI_KEY_SPACE, 0);
    CHECK(next_msg(ui, &m) && m.what == KUI_WHAT_TOGGLE && m.value == 3, "Space toggles");
    key(ui, 'a', KUI_MOD_CTRL);
    CHECK(next_msg(ui, &m) && m.what == KUI_WHAT_ALL, "Ctrl+A chooses all");
    CHECK((key(ui, KUI_KEY_ENTER, KUI_MOD_SHIFT) & KUI_MESSAGE) == 0, "Shift+Enter: nothing");
    /* the ring is round the current item while the keys are used */
    struct canvas a, b;
    canvas_init(&a, 640, 480);
    canvas_init(&b, 640, 480);
    kui_paint(ui, &a.s, true);
    cst.current = 5;
    c_frame(ui);
    check_incremental(ui, &a, "the current item moved");
    kui_paint(ui, &b.s, true);
    CHECK(pixel_at(&a, item[3], 0, item[3].h / 2) != pixel_at(&a, item[5], 0, item[5].h / 2),
          "the ring is round the current item");
    free(a.pixels);
    free(b.pixels);
    char text[1 << 14];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "state=focused,multiple") != NULL || strstr(text, "multiple") != NULL,
          "the meaning tree says several can be chosen");
    /* agents */
    CHECK(kui_act_choose(ui, list, KUI_WHAT_RANGE, 1, 3, KUI_SOURCE_AGENT, 7) == 0 &&
          next_msg(ui, &m) && m.what == KUI_WHAT_RANGE && m.value == 1 && m.last == 3 &&
          m.source == KUI_SOURCE_AGENT && m.agent == 7, "an agent chooses a range");
    CHECK(kui_act_choose(ui, list, KUI_WHAT_TOGGLE, 10, 0, KUI_SOURCE_AGENT, 7) == -ERANGE,
          "past the end");
    CHECK(kui_act_choose(ui, list, KUI_WHAT_RANGE, 1, -1, KUI_SOURCE_AGENT, 7) == -ERANGE,
          "a range past the start");
    CHECK(kui_act_choose(ui, list, KUI_WHAT_CLOSE, 1, 0, KUI_SOURCE_AGENT, 7) == -ENOSYS,
          "not a list's what");
    CHECK(kui_act_choose(ui, c_id("tools", "reload"), KUI_WHAT_PRESS, 0, 0, KUI_SOURCE_AGENT, 7)
          == -ENOSYS, "not a list");
    CHECK(kui_act_choose(ui, 12345, KUI_WHAT_PRESS, 0, 0, KUI_SOURCE_AGENT, 7) == -ENOENT,
          "no such list");
    kui_destroy(ui);

    /* a list of one at a time ignores the modifiers, as before */
    ui = new_ui();
    kui_begin(ui, 300, 200);
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("one"), .width = KUI_GROW, .height = KUI_FIXED(100), .count = 5,
             .value = 1, .msg = 1)
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("i", i))
                kui_text(ui, "x");
    kui_end(ui);
    kui_id one = kui_child_id(root_id(), kui_key("one"));
    kui_act(ui, one, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    CHECK((key(ui, KUI_KEY_DOWN, KUI_MOD_SHIFT) & KUI_MESSAGE) == 0, "single: Shift+Down");
    CHECK((key(ui, 'a', KUI_MOD_CTRL) & KUI_MESSAGE) == 0, "single: Ctrl+A");
    CHECK(kui_act_choose(ui, one, KUI_WHAT_TOGGLE, 1, 0, KUI_SOURCE_AGENT, 1) == -ENOSYS,
          "single: no toggle");
    CHECK(kui_act_choose(ui, one, KUI_WHAT_PRESS, 2, 0, KUI_SOURCE_AGENT, 1) == 0, "single: press");
    kui_destroy(ui);
}

static void test_tooltips(void)
{
    kui_ui *ui = new_ui();
    memset(&cst, 0, sizeof cst);
    c_frame(ui);
    kui_tick(ui, 900);
    struct gfx_rect reload = rect_of(ui, c_id("tools", "reload"));
    struct gfx_rect print = rect_of(ui, c_id("tools", "printb"));
    move_to(ui, reload, 1000);
    kui_tick(ui, 1499);
    CHECK(kui_tick_did(ui) == 0, "no tip before half a second: %u", kui_tick_did(ui));
    uint32_t wait = kui_tick(ui, 1450);
    CHECK(wait == 50, "the tick asks to be called when the tip is due: %u", wait);
    kui_tick(ui, 1500);
    CHECK(kui_tick_did(ui) & KUI_REBUILD, "the tip is due: describe the frame again");
    struct canvas c;
    canvas_init(&c, 640, 480);
    kui_paint(ui, &c.s, true);
    c_frame(ui);
    check_incremental(ui, &c, "the tooltip came");
    canvas_write(&c, "tk3c-tooltip");
    char text[1 << 14];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "tooltip id=") != NULL && strstr(text, "name=\"Read the folder again\"")
          && strstr(text, "name=\"F5\"") != NULL, "the tip and its keys:\n%s", text);
    CHECK(strstr(text, "tip=\"Read the folder again\" shortcut=\"F5\"") != NULL,
          "the button's line tells agents its tip and keys");
    struct gfx_rect tip = rect_of(ui, kui_child_id(root_id(), kui_key("kui-tooltip")));
    CHECK(tip.y >= reload.y + reload.h, "the tip is below its element (%d vs %d)", tip.y,
          reload.y + reload.h);
    /* to another element with a tip: at once (the disabled one too) */
    struct kui_event mv = { .size = sizeof mv, .kind = KUI_EV_POINTER_MOVE,
                            .x = print.x + print.w / 2, .y = print.y + 2, .time_ms = 1600 };
    CHECK(kui_event(ui, &mv) & KUI_REBUILD, "the next tip at once");
    c_frame(ui);
    check_incremental(ui, &c, "the tip moved to the next element");
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "name=\"Print it\"") != NULL, "the disabled button's tip");
    /* a press hides it; it stays hidden while the pointer stays */
    pointer(ui, KUI_EV_POINTER_DOWN, print.x + 2, print.y + 2);
    pointer(ui, KUI_EV_POINTER_UP, print.x + 2, print.y + 2);
    c_frame(ui);
    check_incremental(ui, &c, "the tip went");
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "Print it\"") == NULL || strstr(text, "tooltip id=") == NULL,
          "a press hides the tip");
    kui_tick(ui, 5000);
    CHECK(!(kui_tick_did(ui) & KUI_REBUILD), "not again while the pointer stays");
    free(c.pixels);
    kui_destroy(ui);

    /* through the app loop: the tick asks for a frame, which has the tip */
    memset(&cst, 0, sizeof cst);
    struct kui_app_def def = { .size = sizeof def, .state = &cst, .view = c_app_view,
                               .update = c_app_update };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "app");
    kui_app_frame(app, 640, 480);
    kui_app_tick(app, 900);
    ui = kui_app_ui(app);
    struct gfx_rect r = rect_of(ui, c_id("tools", "reload"));
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE, .x = r.x + 3,
                           .y = r.y + 3, .time_ms = 1000 };
    kui_app_event(app, &e);
    kui_app_frame(app, 640, 480);
    wait = kui_app_tick(app, 1100);
    CHECK(wait == 400, "the app wakes when the tip is due: %u", wait);
    kui_app_tick(app, 1500);
    CHECK(kui_app_frame(app, 640, 480) == 0, "the frame with the tip");
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "Read the folder again\" at=") != NULL ||
          strstr(text, "tooltip id=") != NULL, "the app shows the tip");
    kui_app_destroy(app);
}

static void test_hover_menus(void)
{
    kui_ui *ui = new_ui();
    memset(&cst, 0, sizeof cst);
    cst.open_menu = C_FILE;
    c_frame(ui);
    struct kui_msg m;
    while (kui_message(ui, &m))
        ;
    /* another title of the bar, while File's menu is open: its menu opens */
    move_to(ui, rect_of(ui, c_id("bar", "edit")), 100);
    CHECK(next_msg(ui, &m) && m.msg == C_EDIT && m.value == 1, "Edit opens on hover");
    /* with nothing open, hovering a title does nothing */
    cst.open_menu = 0;
    c_frame(ui);
    move_to(ui, rect_of(ui, c_id("bar", "help")), 200);
    CHECK(!next_msg(ui, &m), "a closed bar doesn't open on hover");
    /* a submenu, after its item has had the pointer 400 ms */
    cst.open_menu = C_FILE;
    c_frame(ui);
    kui_id fm = kui_child_id(root_id(), kui_key("filemenu"));
    move_to(ui, rect_of(ui, kui_child_id(fm, kui_key("recent"))), 1000);
    kui_tick(ui, 1399);
    CHECK(!next_msg(ui, &m), "not yet");
    kui_tick(ui, 1400);
    CHECK((kui_tick_did(ui) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_RECENT,
          "the submenu opens");
    cst.recent_open = true;
    c_frame(ui);
    /* resting on another item closes it */
    move_to(ui, rect_of(ui, kui_child_id(fm, kui_key("open"))), 2000);
    kui_tick(ui, 2400);
    CHECK(next_msg(ui, &m) && m.msg == C_SUB_CLOSE && m.what == KUI_WHAT_CLOSE,
          "the submenu closes when another item has the pointer");
    kui_destroy(ui);
}

static void test_shortcuts(void)
{
    kui_ui *ui = new_ui();
    memset(&cst, 0, sizeof cst);
    c_frame(ui);
    struct kui_msg m;
    CHECK((key(ui, 'q', KUI_MOD_CTRL) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_QUIT &&
          m.value == 9, "Ctrl+Q runs the command");
    CHECK((key(ui, KUI_KEY_F5, 0) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_RELOAD,
          "F5 presses Reload");
    CHECK((key(ui, 'l', KUI_MOD_CTRL) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_PATH,
          "Ctrl+L asks for the path");
    cst.print_disabled = true;
    c_frame(ui);
    CHECK((key(ui, 'p', KUI_MOD_CTRL) & KUI_MESSAGE) == 0, "a disabled command does nothing");
    CHECK((key(ui, 'w', KUI_MOD_CTRL) & KUI_HANDLED) == 0, "an unknown shortcut is the program's");
    /* the focused text box keeps its own keys */
    kui_act(ui, c_id("tools", "box"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    struct kui_clipboard none = { 0 };
    kui_set_clipboard(ui, &none);
    key(ui, 'a', KUI_MOD_CTRL);
    CHECK(!next_msg(ui, &m) || m.msg != C_QUIT, "Ctrl+A in a text box is the box's");
    CHECK((key(ui, 'q', KUI_MOD_CTRL) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_QUIT,
          "Ctrl+Q from a text box still runs");
    /* in a dialog, only the dialog's */
    cst.dialog = true;
    c_frame(ui);
    while (kui_message(ui, &m))
        ;
    CHECK((key(ui, 'q', KUI_MOD_CTRL) & KUI_MESSAGE) == 0, "the window's commands wait");
    CHECK((key(ui, 'k', KUI_MOD_CTRL) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_DLG_OK,
          "the dialog's own work");
    cst.dialog = false;
    c_frame(ui);
    /* agents find commands in the meaning tree and press them */
    kui_id quit = find_by_name(ui, "command", "Quit");
    CHECK(quit != 0 && kui_act(ui, quit, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == 0 &&
          next_msg(ui, &m) && m.msg == C_QUIT && m.source == KUI_SOURCE_AGENT, "an agent quits");
    char text[1 << 14];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "command id=") != NULL &&
          strstr(text, "name=\"Quit\" actions=press at=") != NULL &&
          strstr(text, "shortcut=\"Ctrl+Q\"") != NULL, "a command's line:\n%s", text);
    /* names and parsing */
    static const struct { uint32_t keys; const char *name; } names[] = {
        { KUI_SHORTCUT(KUI_MOD_CTRL, 's'), "Ctrl+S" },
        { KUI_SHORTCUT(KUI_MOD_CTRL | KUI_MOD_SHIFT, 'z'), "Ctrl+Shift+Z" },
        { KUI_SHORTCUT(KUI_MOD_ALT, KUI_KEY_F4), "Alt+F4" },
        { KUI_SHORTCUT(0, KUI_KEY_DELETE), "Delete" },
        { KUI_SHORTCUT(KUI_MOD_CTRL | KUI_MOD_ALT | KUI_MOD_SHIFT, KUI_KEY_PAGE_DOWN),
          "Ctrl+Alt+Shift+PageDown" },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char out[32];
        uint32_t back = 0;
        CHECK(kui_shortcut_name(names[i].keys, out, sizeof out) > 0 &&
              strcmp(out, names[i].name) == 0 &&
              kui_shortcut_parse(out, strlen(out), &back) && back == names[i].keys,
              "shortcut %s", names[i].name);
    }
    uint32_t got;
    CHECK(kui_shortcut_parse("shift+ctrl+z", 12, &got) &&
          got == KUI_SHORTCUT(KUI_MOD_CTRL | KUI_MOD_SHIFT, 'z'), "any order and case");
    static const char *const bad[] = { "", "Ctrl+", "+S", "Ctrl+Ctrl+S", "S", "Shift+S",
                                       "Ctrl+Tab", "Esc", "Ctrl+SS", "Meta+S", "F13" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!kui_shortcut_parse(bad[i], strlen(bad[i]), &got), "\"%s\" isn't keys", bad[i]);
    char out[32];
    CHECK(kui_shortcut_name(KUI_SHORTCUT(0, 'x'), out, sizeof out) == 0 && out[0] == '\0' &&
          kui_shortcut_name(KUI_SHORTCUT(8, 'x'), out, sizeof out) == 0 &&
          kui_shortcut_name(KUI_SHORTCUT(KUI_MOD_CTRL, 'x'), out, 8) == 0,
          "no name for what isn't a shortcut, or no room");
    kui_destroy(ui);
}

static void test_access_keys(const struct kui_theme *dark)
{
    kui_ui *ui = new_ui();
    kui_set_theme(ui, dark);
    memset(&cst, 0, sizeof cst);
    c_frame(ui);
    struct kui_msg m;
    kui_id file = c_id("bar", "file"), edit = c_id("bar", "edit"), help = c_id("bar", "help");
    CHECK(find_by_name(ui, "menutitle", "File") == file &&
          find_by_name(ui, "menutitle", "Help") == help, "the marks aren't in the names");
    /* Alt held: the letters are underlined, and only the titles change */
    struct canvas c;
    canvas_init(&c, 640, 480);
    kui_paint(ui, &c.s, true);
    struct gfx_rect fr = rect_of(ui, file);
    uint64_t before = canvas_hash(&c);
    struct kui_event alt = { .size = sizeof alt, .kind = KUI_EV_MODIFIERS,
                             .modifiers = KUI_MOD_ALT };
    CHECK(kui_event(ui, &alt) & KUI_REDRAW, "Alt down: the underlines");
    struct gfx_rect bar = rect_of(ui, c_id("bar", NULL));
    CHECK(gfx_rect_contains(bar, kui_damage(ui)->rects[0].x, kui_damage(ui)->rects[0].y),
          "only the menu bar is redrawn");
    check_incremental(ui, &c, "Alt held");
    CHECK(canvas_hash(&c) != before, "something is underlined");
    uint32_t lit = 0;
    for (int32_t y = fr.y; y < fr.y + fr.h; y++)
        for (int32_t x = fr.x; x < fr.x + fr.w; x++)
            lit += c.pixels[y * 640 + x] != 0;
    alt.modifiers = 0;
    kui_event(ui, &alt);
    check_incremental(ui, &c, "Alt let go");
    CHECK(canvas_hash(&c) == before, "Alt let go: as before");
    /* Alt+E opens Edit and gives it the keys */
    CHECK((key(ui, 'e', KUI_MOD_ALT) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_EDIT &&
          m.value == 1 && kui_focused(ui) == edit, "Alt+E");
    CHECK((key(ui, 'x', KUI_MOD_ALT) & KUI_HANDLED) == 0, "Alt+X: no such menu");
    /* F10: the bar takes the keys, and gives them back */
    kui_act(ui, c_id("tools", "box"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key(ui, KUI_KEY_F10, 0);
    CHECK(kui_focused(ui) == file, "F10: the first title");
    check_incremental(ui, &c, "the bar has the keys: underlined");
    key(ui, KUI_KEY_F10, 0);
    CHECK(kui_focused(ui) == c_id("tools", "box"), "F10 again: back");
    key(ui, KUI_KEY_ALT, 0);
    CHECK(kui_focused(ui) == file, "Alt alone: the bar");
    /* a letter on the bar opens its menu: l is Help's (He&lp) */
    struct kui_event t = { .size = sizeof t, .kind = KUI_EV_TEXT, .text = "l", .text_len = 1 };
    CHECK((kui_event(ui, &t) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_HELP,
          "l opens Help");
    key(ui, KUI_KEY_ESCAPE, 0);
    CHECK(kui_focused(ui) == c_id("tools", "box"), "Esc on the bar: back");
    /* in an open menu: a letter presses its item; two with one letter take
     * turns (Save &As is a, Save is s; Reopen and Recent are r) */
    cst.open_menu = C_FILE;
    c_frame(ui);
    kui_id fm = kui_child_id(root_id(), kui_key("filemenu"));
    CHECK(node_in_menu_focus(ui, fm), "the menu has the keys");
    t.text = "s";
    CHECK((kui_event(ui, &t) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_SAVE, "s: Save");
    t.text = "A";
    CHECK((kui_event(ui, &t) & KUI_MESSAGE) && next_msg(ui, &m) && m.msg == C_SAVE_AS,
          "A: Save As");
    t.text = "r";
    kui_event(ui, &t);
    CHECK(!next_msg(ui, &m) && kui_focused(ui) == kui_child_id(fm, kui_key("recent")),
          "r: to Recent, not pressed (two have r)");
    kui_event(ui, &t);
    CHECK(kui_focused(ui) == kui_child_id(fm, kui_key("reopen")), "r again: Reopen");
    kui_event(ui, &t);
    CHECK(kui_focused(ui) == kui_child_id(fm, kui_key("recent")), "r again: round");
    t.text = "z";
    CHECK((kui_event(ui, &t) & KUI_MESSAGE) == 0, "z: nothing");
    check_incremental(ui, &c, "keys in the menu");
    canvas_write(&c, "tk3c-access-keys");     /* the menu by keys: underlined */
    (void)lit;
    free(c.pixels);
    kui_destroy(ui);
}


/* ------------------------------------------------------------- TK4 -- */

static uint32_t painted_state;
static int painted;
static void state_paint(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user; (void)theme; (void)scale;
    painted++;
    painted_state = state;
    gfx_fill_rect(s, r, (state & KUI_ST_HOT) ? 0xFFFF0000u : 0xFF0000FFu);
}

struct keys_state { int keys, texts; int64_t key, mods; char text[8]; };
static int setups;
static int k_setup(kui_app *app, void *user)
{
    (void)app;
    setups++;
    return user != NULL ? -EIO : 0;
}
static void k_view(kui_ui *ui, const void *state, void *user)
{
    (void)state; (void)user;
    kui_button(ui, "B", KUI_KEY("b"), .msg = 9);
}
static void k_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app; (void)user;
    struct keys_state *k = state;
    if (m->msg != 5)
        return;
    if (m->what == KUI_WHAT_KEY) {
        k->keys++;
        k->key = m->value;
        k->mods = m->last;
    } else if (m->what == KUI_WHAT_TEXT) {
        k->texts++;
        memcpy(k->text, m->text, m->text_len < 7 ? m->text_len : 7);
    }
}

static void test_tk4(const struct kui_theme *dark)
{
    /* .font_size: the token's style at that size, scaled */
    kui_ui *ui = new_ui();
    kui_set_theme(ui, dark);
    kui_begin(ui, 400, 200);
    kui_text(ui, "Wide", KUI_KEY("a"), .font = KUI_FONT(KUI_F_STRONG));
    kui_text(ui, "Wide", KUI_KEY("b"), .font = KUI_FONT(KUI_F_STRONG), .font_size = 28);
    kui_text(ui, "Wide", KUI_KEY("c"), .font = KUI_FONT(KUI_F_STRONG), .font_size = 999);
    CHECK(kui_end(ui) == 0, "font sizes");
    struct gfx_rect a = rect_of(ui, kui_child_id(root_id(), kui_key("a")));
    struct gfx_rect b = rect_of(ui, kui_child_id(root_id(), kui_key("b")));
    struct gfx_rect c = rect_of(ui, kui_child_id(root_id(), kui_key("c")));
    CHECK(b.h == gfx_font_get(GFX_FONT_SANS_BOLD, 28)->line_height && b.w > a.w,
          "28-point bold: %d tall", b.h);
    CHECK(c.h == gfx_font_get(GFX_FONT_SANS_BOLD, KUI_THEME_FONT_MAX)->line_height,
          "a size past the limit is the limit");
    kui_set_scale(ui, 150);
    kui_begin(ui, 600, 300);
    kui_text(ui, "Wide", KUI_KEY("b"), .font = KUI_FONT(KUI_F_STRONG), .font_size = 20);
    kui_end(ui);
    b = rect_of(ui, kui_child_id(root_id(), kui_key("b")));
    CHECK(b.h == gfx_font_get(GFX_FONT_SANS_BOLD, 30)->line_height, "20 points at 150%%: 30");
    int32_t pw, ph;
    kui_frame_points(ui, &pw, &ph);
    CHECK(pw == 400 && ph == 200, "the frame in points: %dx%d", pw, ph);
    kui_destroy(ui);

    /* a painter with the state: redrawn when it changes, given it */
    ui = new_ui();
    struct kui_painter painter = { .paint_state = state_paint };
    kui_begin(ui, 200, 100);
    kui_custom(ui, KUI_KEY("c"), .width = KUI_FIXED(50), .height = KUI_FIXED(30),
               .painter = &painter, .msg = 1);
    kui_end(ui);
    struct canvas cv;
    canvas_init(&cv, 200, 100);
    kui_paint(ui, &cv.s, true);
    CHECK(painted == 1 && painted_state == 0, "painted plain");
    struct gfx_rect r = rect_of(ui, kui_child_id(root_id(), kui_key("c")));
    pointer(ui, KUI_EV_POINTER_MOVE, r.x + 5, r.y + 5);
    check_incremental(ui, &cv, "a state painter under the pointer");
    CHECK((painted_state & KUI_ST_HOT) && pixel_at(&cv, r, 2, 2) == 0xFFFF0000u,
          "painted hot");
    pointer(ui, KUI_EV_POINTER_DOWN, r.x + 5, r.y + 5);
    check_incremental(ui, &cv, "pressed");
    CHECK(painted_state & KUI_ST_PRESSED, "painted pressed");
    free(cv.pixels);
    kui_destroy(ui);

    /* GROW shares spread the leftover pixels: 4 in 103 with gaps of 6 are
     * the calculator's columns (edges at (room + gap) * i / 4) */
    ui = new_ui();
    kui_begin(ui, 400, 100);
    kui_row(ui, KUI_KEY("r"), .width = KUI_FIXED(103), .gap = 6)
        for (int i = 0; i < 4; i++)
            kui_box(ui, KUI_KEY_N("c", (uint64_t)i), .width = KUI_GROW, .height = KUI_FIXED(5));
    kui_end(ui);
    kui_id row = kui_child_id(root_id(), kui_key("r"));
    for (int i = 0; i < 4; i++) {
        struct gfx_rect cell = rect_of(ui, kui_child_id(row, kui_key_n("c", (uint64_t)i)));
        int32_t x0 = (103 + 6) * i / 4, x1 = (103 + 6) * (i + 1) / 4 - 6;
        CHECK(cell.x == x0 && cell.w == x1 - x0, "cell %d: %d+%d, wanted %d+%d", i, cell.x,
              cell.w, x0, x1 - x0);
    }
    kui_destroy(ui);

    /* keys no element used, to the app; setup runs once, and its error
     * stops the app */
    struct keys_state ks = { 0 };
    struct kui_app_def def = { .size = sizeof def, .state = &ks, .view = k_view,
                               .update = k_update, .keys_msg = 5, .setup = k_setup };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0 && setups == 1, "setup ran");
    kui_app_frame(app, 200, 100);
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = KUI_KEY_F9,
                           .modifiers = KUI_MOD_SHIFT };
    CHECK(kui_app_event(app, &e) & KUI_HANDLED, "a key to the app");
    CHECK(ks.keys == 1 && ks.key == KUI_KEY_F9 && ks.mods == KUI_MOD_SHIFT, "its key");
    struct kui_event t = { .size = sizeof t, .kind = KUI_EV_TEXT, .text = "7", .text_len = 1 };
    kui_app_event(app, &t);
    CHECK(ks.texts == 1 && ks.text[0] == '7', "its text");
    kui_act(kui_app_ui(app), kui_child_id(root_id(), kui_key("b")), KUI_ACT_FOCUS,
            KUI_SOURCE_PERSON, 0);
    e.key = KUI_KEY_ENTER;
    e.modifiers = 0;
    kui_app_event(app, &e);
    CHECK(ks.keys == 1, "a key the focused button used isn't the app's");
    kui_app_destroy(app);
    def.user = &ks;
    app = NULL;
    CHECK(kui_app_create(&def, &app) == -EIO && app == NULL, "setup's error stops the app");
}

/* TK4: a KUI_TRACK custom element gets its pointer as messages (Calendar's
 * body: hover, press with double-clicks, drag, release, wheel); without a
 * message, or on another kind, the flag is dropped. */
static bool next_track(kui_ui *ui, uint32_t what, struct kui_msg *m)
{
    return kui_message(ui, m) && m->msg == 7 && m->what == what;
}

static void track_event(kui_ui *ui, uint32_t kind, int32_t x, int32_t y, uint64_t time,
                        int32_t delta)
{
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = 1,
                           .time_ms = time, .delta = delta };
    kui_event(ui, &e);
}

static void track_view(kui_ui *ui, uint32_t msg)
{
    kui_begin(ui, 300, 200);
    kui_column(ui, KUI_KEY("col")) {
        kui_box(ui, KUI_KEY("pad"), .height = KUI_FIXED(20));
        kui_custom(ui, KUI_KEY("t"), .width = KUI_FIXED(100), .height = KUI_FIXED(50),
                   .msg = msg, .flags = KUI_TRACK);
        kui_button(ui, "B", KUI_KEY("b"), .msg = 9);
    }
    kui_end(ui);
}

static void test_track(void)
{
    kui_ui *ui = new_ui();
    track_view(ui, 7);
    struct gfx_rect r = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("col")), kui_key("t")));
    struct kui_msg m;
    CHECK(r.y == 20 && r.w == 100, "the tracked element at y 20: " RECT_FMT, RECT_ARGS(r));

    track_event(ui, KUI_EV_POINTER_MOVE, r.x + 10, r.y + 5, 0, 0);
    CHECK(next_track(ui, KUI_WHAT_HOVER, &m) && m.x == 10 && m.y == 5, "hover, in the element");
    track_event(ui, KUI_EV_POINTER_MOVE, r.x + 11, r.y + 5, 0, 0);
    CHECK(next_track(ui, KUI_WHAT_HOVER, &m) && m.x == 11, "each move over it");

    track_event(ui, KUI_EV_POINTER_DOWN, r.x + 11, r.y + 5, 1000, 0);
    CHECK(next_track(ui, KUI_WHAT_DOWN, &m) && m.last == 1 && m.x == 11, "a press: one click");
    track_event(ui, KUI_EV_POINTER_MOVE, r.x + 150, r.y + 80, 0, 0);
    CHECK(next_track(ui, KUI_WHAT_DRAG, &m) && m.x == 150 && m.y == 80,
          "a drag, outside the element too");
    CHECK(!kui_message(ui, &m), "a drag sends no hover or leave");
    track_event(ui, KUI_EV_POINTER_UP, r.x + 150, r.y + 80, 0, 0);
    CHECK(next_track(ui, KUI_WHAT_UP, &m) && m.value == 0, "let go elsewhere: value 0");
    CHECK(!kui_message(ui, &m), "no click message after a tracked release");

    /* a double-click: two presses close in time and place; a third starts again */
    track_event(ui, KUI_EV_POINTER_DOWN, r.x + 20, r.y + 20, 5000, 0);
    CHECK(next_track(ui, KUI_WHAT_DOWN, &m) && m.last == 1, "first press");
    track_event(ui, KUI_EV_POINTER_UP, r.x + 20, r.y + 20, 5050, 0);
    CHECK(next_track(ui, KUI_WHAT_UP, &m) && m.value == 1, "let go over it: value 1");
    track_event(ui, KUI_EV_POINTER_DOWN, r.x + 21, r.y + 20, 5200, 0);
    CHECK(next_track(ui, KUI_WHAT_DOWN, &m) && m.last == 2, "second press: a double-click");
    track_event(ui, KUI_EV_POINTER_UP, r.x + 21, r.y + 20, 5250, 0);
    kui_message(ui, &m);
    track_event(ui, KUI_EV_POINTER_DOWN, r.x + 21, r.y + 20, 5400, 0);
    CHECK(next_track(ui, KUI_WHAT_DOWN, &m) && m.last == 1, "a third press starts again");
    track_event(ui, KUI_EV_POINTER_UP, r.x + 21, r.y + 20, 5450, 0);
    kui_message(ui, &m);
    track_event(ui, KUI_EV_POINTER_DOWN, r.x + 21, r.y + 20, 9000, 0);
    CHECK(next_track(ui, KUI_WHAT_DOWN, &m) && m.last == 1, "too late for a double-click");

    /* the window loses the keys mid-press: the press ends, nowhere */
    struct kui_event lost = { .size = sizeof lost, .kind = KUI_EV_FOCUS_LOST };
    kui_event(ui, &lost);
    CHECK(next_track(ui, KUI_WHAT_UP, &m) && m.value == 0 && m.x == 0 && m.y == 0,
          "focus lost: up, value 0");

    track_event(ui, KUI_EV_WHEEL, r.x + 5, r.y + 5, 0, 3);
    CHECK(next_track(ui, KUI_WHAT_WHEEL, &m) && m.value == 3, "the wheel: 3 lines");
    track_event(ui, KUI_EV_WHEEL, r.x + 5, r.y + 5, 0, -100000);
    CHECK(next_track(ui, KUI_WHAT_WHEEL, &m) && m.value == -100, "a wild wheel is held to 100");

    track_event(ui, KUI_EV_POINTER_MOVE, r.x + 5, r.y + 5, 0, 0);
    kui_message(ui, &m);
    struct gfx_rect b = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("col")), kui_key("b")));
    track_event(ui, KUI_EV_POINTER_MOVE, b.x + 2, b.y + 2, 0, 0);
    CHECK(next_track(ui, KUI_WHAT_LEAVE, &m), "moving off it: leave");
    CHECK(!kui_message(ui, &m), "the button sends nothing for a move");
    track_event(ui, KUI_EV_POINTER_MOVE, r.x + 5, r.y + 5, 0, 0);
    kui_message(ui, &m);
    struct kui_event gone = { .size = sizeof gone, .kind = KUI_EV_POINTER_LEAVE };
    kui_event(ui, &gone);
    CHECK(next_track(ui, KUI_WHAT_LEAVE, &m), "the pointer left the window: leave");

    /* removed while held: nothing more, nothing broken */
    track_event(ui, KUI_EV_POINTER_DOWN, r.x + 5, r.y + 5, 20000, 0);
    kui_message(ui, &m);
    kui_begin(ui, 300, 200);
    kui_end(ui);
    track_event(ui, KUI_EV_POINTER_MOVE, r.x + 30, r.y + 5, 0, 0);
    track_event(ui, KUI_EV_POINTER_UP, r.x + 30, r.y + 5, 0, 0);
    CHECK(!kui_message(ui, &m), "a removed element sends nothing");
    kui_destroy(ui);

    /* no message: no tracking; it is an ordinary quiet custom element */
    ui = new_ui();
    track_view(ui, 0);
    track_event(ui, KUI_EV_POINTER_MOVE, r.x + 10, r.y + 5, 0, 0);
    track_event(ui, KUI_EV_POINTER_DOWN, r.x + 10, r.y + 5, 1000, 0);
    track_event(ui, KUI_EV_POINTER_UP, r.x + 10, r.y + 5, 1010, 0);
    CHECK(!kui_message(ui, &m), "a custom without a message doesn't track");
    kui_destroy(ui);

    /* on another kind the flag is dropped: a button still clicks */
    ui = new_ui();
    kui_begin(ui, 300, 200);
    kui_button(ui, "B", KUI_KEY("b"), .msg = 9, .flags = KUI_TRACK);
    kui_end(ui);
    b = rect_of(ui, kui_child_id(root_id(), kui_key("b")));
    track_event(ui, KUI_EV_POINTER_MOVE, b.x + 2, b.y + 2, 0, 0);
    track_event(ui, KUI_EV_POINTER_DOWN, b.x + 2, b.y + 2, 1000, 0);
    track_event(ui, KUI_EV_POINTER_UP, b.x + 2, b.y + 2, 1010, 0);
    CHECK(kui_message(ui, &m) && m.msg == 9 && m.what != KUI_WHAT_DOWN, "a button keeps clicking");
    CHECK(!kui_message(ui, &m), "and sends nothing else");
    kui_destroy(ui);
}

/* ------------------------------------------------------------- TK4c -- */

/* A share bar of `n` shares in a bar `width` points wide; the shares'
 * rectangles into r. */
static void bar_widths(kui_ui *ui, int32_t width, uint16_t gap, uint16_t min,
                       const uint64_t *sizes, size_t n, struct gfx_rect *r)
{
    kui_begin(ui, 1000, 200);
    kui_sharebar(ui, KUI_KEY("bar"), .width = KUI_FIXED(width), .height = KUI_FIXED(64),
                 .gap = gap, .item_width = min)
        for (size_t i = 0; i < n; i++)
            kui_share(ui, KUI_KEY_N("s", i), .share = sizes[i]);
    CHECK(kui_end(ui) == 0, "the bar's frame");
    kui_id bar = kui_child_id(root_id(), kui_key("bar"));
    for (size_t i = 0; i < n; i++)
        r[i] = rect_of(ui, kui_child_id(bar, kui_key_n("s", i)));
}

/* The share bar's widths: Disks' map, moved into the toolkit with its
 * tests (they were Disks' self-test's). */
static void test_share_layout(void)
{
    kui_ui *ui = new_ui();
    struct gfx_rect r[5];
    static const uint64_t even[3] = { 100, 100, 200 };
    bar_widths(ui, 400, 0, 10, even, 3, r);
    CHECK(r[0].w == 100 && r[1].w == 100 && r[2].w == 200 && r[2].x == 200,
          "proportional: %d %d %d at %d", r[0].w, r[1].w, r[2].w, r[2].x);
    CHECK(r[0].h == 64 && r[2].h == 64, "as tall as the bar");
    static const uint64_t tiny[3] = { 1, 1000000, 1000000 };
    bar_widths(ui, 503, 3, 40, tiny, 3, r);
    CHECK(r[0].w == 40 && r[0].w + r[1].w + r[2].w + 2 * 3 == 503 && r[1].x == 43,
          "a tiny one gets the minimum: %d %d %d", r[0].w, r[1].w, r[2].w);
    CHECK(r[1].w >= 40 && r[2].w >= 40 && r[1].w - r[2].w <= 1 && r[2].w - r[1].w <= 1,
          "the rest share what is left");
    static const uint64_t many[5] = { 1, 2, 3, 4, 5 };
    bar_widths(ui, 100, 0, 40, many, 5, r);
    CHECK(r[0].w + r[1].w + r[2].w + r[3].w + r[4].w == 100 && r[1].w == 20,
          "too many for the minimum: equal");
    static const uint64_t huge[2] = { 1ull << 40, 3ull << 40 };
    bar_widths(ui, 800, 0, 10, huge, 2, r);
    CHECK(r[0].w == 200 && r[1].w == 600, "a 2 TiB disk's sectors don't overflow");
    static const uint64_t most[2] = { UINT64_MAX, UINT64_MAX };
    bar_widths(ui, 800, 0, 10, most, 2, r);
    CHECK(r[0].w == 400 && r[1].w == 400, "the largest sizes: halves (%d %d)", r[0].w, r[1].w);
    static const uint64_t none[2] = { 0, 0 };
    bar_widths(ui, 101, 0, 10, none, 2, r);
    CHECK(r[0].w + r[1].w == 101 && (r[0].w == 51 || r[1].w == 51), "size 0 counts as 1; "
          "the pixel left goes to the widest");
    static const uint64_t rest[3] = { 10, 10, 10 };
    bar_widths(ui, 100, 0, 0, rest, 3, r);
    CHECK(r[0].w == 34 && r[1].w == 33 && r[2].w == 33, "the remainder to the (first) widest: "
          "%d %d %d", r[0].w, r[1].w, r[2].w);
    kui_set_scale(ui, 150);
    bar_widths(ui, 503, 3, 40, tiny, 3, r);
    CHECK(r[0].w == 60, "the minimum is points: 60 pixels at 150%% (%d)", r[0].w);
    kui_destroy(ui);
}

static void share_view(kui_ui *ui, int32_t chosen, uint32_t flags, uint32_t msg)
{
    struct kui_range in;
    kui_begin(ui, 400, 200);
    kui_column(ui, KUI_KEY("col"), .pad = KUI_EDGES(10)) {
        kui_sharebar(ui, KUI_KEY("bar"), .width = KUI_FIXED(300), .height = KUI_FIXED(64),
                     .gap = 3, .value = chosen, .msg = msg, .flags = flags,
                     .placeholder = "No partitions.") {
            kui_share(ui, KUI_KEY("a"), .share = 300, .checked = chosen == 0,
                      .color = KUI_ARGB(0xFF2D7DD2u), .value = 40, .max = 100)
                kui_text(ui, "PHOTOS", KUI_KEY("t"));
            kui_share(ui, KUI_KEY("f"), .share = 100, .variant = KUI_SHARE_FREE,
                      .checked = chosen == 1);
            kui_share(ui, KUI_KEY("b"), .share = 200, .checked = chosen == 2);
        }
        kui_list(ui, in, KUI_KEY("list"), .width = KUI_FIXED(200), .height = KUI_FIXED(60),
                 .count = 3, .value = 0, .msg = 5)
            for (uint32_t i = in.first; i < in.first + in.count; i++)
                kui_item(ui, .value = (int32_t)i, KUI_KEY_N("i", i), .checked = i == 0)
                    kui_text(ui, "row");
        kui_row(ui, KUI_KEY("row")) {
            kui_button(ui, "B", KUI_KEY("btn"), .msg = 9);
            kui_custom(ui, KUI_KEY("trk"), .width = KUI_FIXED(40), .height = KUI_FIXED(20),
                       .msg = 11, .flags = KUI_TRACK);
        }
    }
    CHECK(kui_end(ui) == 0, "the share view");
}

static void click_at(kui_ui *ui, int32_t x, int32_t y, uint32_t button)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE, .x = x, .y = y };
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_DOWN;
    e.button = button;
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
}

static void test_share_input(const struct kui_theme *dark)
{
    kui_ui *ui = new_ui();
    kui_set_theme(ui, dark);
    share_view(ui, 0, 0, 3);
    kui_id col = kui_child_id(root_id(), kui_key("col"));
    kui_id bar = kui_child_id(col, kui_key("bar"));
    struct gfx_rect a = rect_of(ui, kui_child_id(bar, kui_key("a")));
    struct gfx_rect f = rect_of(ui, kui_child_id(bar, kui_key("f")));
    struct gfx_rect b = rect_of(ui, kui_child_id(bar, kui_key("b")));
    struct kui_msg m;
    CHECK(a.x == 10 && a.w + f.w + b.w + 6 == 300 && f.x == a.x + a.w + 3, "three shares");

    /* a click chooses by place; the bar takes the keys */
    click_at(ui, b.x + 5, b.y + 5, 1);
    CHECK(kui_message(ui, &m) && m.msg == 3 && m.value == 2 && m.element == bar &&
          m.what == KUI_WHAT_PRESS, "a click on the third: place 2");
    CHECK(kui_focused(ui) == bar, "the bar has the keys");
    CHECK(!kui_message(ui, &m), "one message");

    /* the keys, from the chosen one (the program moves .value) */
    share_view(ui, 1, 0, 3);
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_HANDLED) && kui_message(ui, &m) && m.value == 2,
          "Right: the next");
    CHECK((key(ui, KUI_KEY_LEFT, 0) & KUI_HANDLED) && kui_message(ui, &m) && m.value == 0,
          "Left: the one before");
    CHECK((key(ui, KUI_KEY_END, 0) & KUI_HANDLED) && kui_message(ui, &m) && m.value == 2, "End");
    CHECK((key(ui, KUI_KEY_HOME, 0) & KUI_HANDLED) && kui_message(ui, &m) && m.value == 0, "Home");
    share_view(ui, 2, 0, 3);
    CHECK((key(ui, KUI_KEY_RIGHT, 0) & KUI_HANDLED) && !kui_message(ui, &m),
          "Right on the last: nothing to say");
    share_view(ui, -1, 0, 3);
    CHECK((key(ui, KUI_KEY_LEFT, 0) & KUI_HANDLED) && kui_message(ui, &m) && m.value == 0,
          "none chosen: the first");
    CHECK(!(key(ui, KUI_KEY_UP, 0) & KUI_HANDLED) || !kui_message(ui, &m),
          "Up isn't the bar's");

    /* agents choose by place, within the shares */
    CHECK(kui_act_value(ui, bar, 1, KUI_SOURCE_AGENT, 4) == 0 && kui_message(ui, &m) &&
          m.value == 1 && m.source == KUI_SOURCE_AGENT && m.agent == 4, "an agent chooses");
    CHECK(kui_act_value(ui, bar, 3, KUI_SOURCE_AGENT, 4) == -ERANGE, "past the shares");
    CHECK(kui_act_value(ui, bar, -1, KUI_SOURCE_AGENT, 4) == -ERANGE, "before them");

    /* the meaning tree */
    static char text[8192];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "sharebar id=") != NULL && strstr(text, "actions=choose,focus") != NULL &&
          strstr(text, "chosen=-1") != NULL, "the bar in the meaning tree");
    CHECK(strstr(text, "share id=") != NULL && strstr(text, "share=300 used=40/100") != NULL &&
          strstr(text, "share=100 free") != NULL, "its shares: %s", text);

    /* disabled: no clicks, no keys, no agents; no message: no Tab stop */
    share_view(ui, 0, KUI_DISABLED, 3);
    click_at(ui, b.x + 5, b.y + 5, 1);
    CHECK(!kui_message(ui, &m), "a disabled bar's shares don't click");
    CHECK(kui_act_value(ui, bar, 1, KUI_SOURCE_AGENT, 4) == -EPERM, "nor take agents");
    CHECK(kui_act(ui, bar, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == -EPERM, "nor the keys");
    share_view(ui, 0, 0, 0);
    CHECK(kui_act(ui, bar, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == -ENOSYS,
          "no message: no Tab stop");
    CHECK(kui_act_value(ui, bar, 1, KUI_SOURCE_AGENT, 4) == -ENOSYS, "nor a choice");
    click_at(ui, b.x + 5, b.y + 5, 1);
    CHECK(!kui_message(ui, &m), "nor a click");

    /* menus: a right-click on a share, an item, a tracking custom; not a button */
    share_view(ui, 0, 0, 3);
    click_at(ui, f.x + 4, f.y + 6, 3);
    CHECK(kui_message(ui, &m) && m.msg == 3 && m.what == KUI_WHAT_MENU && m.value == 1 &&
          m.x == f.x + 4 && m.y == f.y + 6 && m.element == bar, "right-click on a share");
    CHECK(!kui_message(ui, &m), "a right-click doesn't choose too");
    kui_id list = kui_child_id(col, kui_key("list"));
    struct gfx_rect i1 = rect_of(ui, kui_child_id(list, kui_key_n("i", 1)));
    click_at(ui, i1.x + 3, i1.y + 3, 3);
    CHECK(kui_message(ui, &m) && m.msg == 5 && m.what == KUI_WHAT_MENU && m.value == 1 &&
          m.element == list && m.y == i1.y + 3, "right-click on a list's item");
    CHECK(kui_focused(ui) == list, "its list takes the keys");
    kui_id row = kui_child_id(col, kui_key("row"));
    struct gfx_rect btn = rect_of(ui, kui_child_id(row, kui_key("btn")));
    click_at(ui, btn.x + 3, btn.y + 3, 3);
    CHECK(!kui_message(ui, &m), "a button has no menu (and isn't pressed)");
    struct gfx_rect trk = rect_of(ui, kui_child_id(row, kui_key("trk")));
    click_at(ui, trk.x + 3, trk.y + 3, 3);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_HOVER, "the move there: its hover");
    CHECK(kui_message(ui, &m) && m.msg == 11 && m.what == KUI_WHAT_MENU &&
          m.x == trk.x + 3, "right-click on a tracking custom: window pixels");
    CHECK(!kui_message(ui, &m), "and no press");

    /* the Menu key and Shift+F10: about the chosen one, at its bottom left */
    kui_act(ui, bar, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    CHECK((key(ui, KUI_KEY_MENU, 0) & KUI_HANDLED) && kui_message(ui, &m) &&
          m.what == KUI_WHAT_MENU && m.value == 0 && m.x == a.x && m.y == a.y + a.h,
          "the Menu key on the bar");
    kui_act(ui, list, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    struct gfx_rect i0 = rect_of(ui, kui_child_id(list, kui_key_n("i", 0)));
    CHECK((key(ui, KUI_KEY_F10, KUI_MOD_SHIFT) & KUI_HANDLED) && kui_message(ui, &m) &&
          m.what == KUI_WHAT_MENU && m.msg == 5 && m.value == 0 && m.y == i0.y + i0.h,
          "Shift+F10 on the list");
    kui_act(ui, kui_child_id(row, kui_key("btn")), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    CHECK(!(key(ui, KUI_KEY_MENU, 0) & KUI_MESSAGE) && !kui_message(ui, &m),
          "the Menu key on a button: not the toolkit's");

    /* agents ask too */
    CHECK(kui_act(ui, kui_child_id(bar, kui_key("b")), KUI_ACT_MENU, KUI_SOURCE_AGENT, 6) == 0 &&
          kui_message(ui, &m) && m.what == KUI_WHAT_MENU && m.value == 2 &&
          m.source == KUI_SOURCE_AGENT && m.agent == 6, "an agent asks about a share");
    CHECK(kui_act(ui, bar, KUI_ACT_MENU, KUI_SOURCE_AGENT, 6) == 0 && kui_message(ui, &m) &&
          m.value == 0, "... or the bar's chosen one");
    CHECK(kui_act(ui, kui_child_id(row, kui_key("btn")), KUI_ACT_MENU, KUI_SOURCE_AGENT, 6) ==
          -ENOSYS, "a button has no menu");
    kui_destroy(ui);
}

static void test_share_paint(const struct kui_theme *dark)
{
    kui_ui *ui = new_ui();
    kui_set_theme(ui, dark);
    share_view(ui, 0, 0, 3);
    kui_id bar = kui_child_id(kui_child_id(root_id(), kui_key("col")), kui_key("bar"));
    struct gfx_rect a = rect_of(ui, kui_child_id(bar, kui_key("a")));
    struct gfx_rect b = rect_of(ui, kui_child_id(bar, kui_key("b")));
    struct gfx_rect f = rect_of(ui, kui_child_id(bar, kui_key("f")));
    struct canvas c;
    canvas_init(&c, 400, 200);
    kui_paint(ui, &c.s, true);
    const uint32_t *t = dark->color;
    uint32_t blue = 0xFF2D7DD2u;
    CHECK(pixel_at(&c, a, a.w / 2, 1) == gfx_premultiply(blue), "the colour's band on top");
    CHECK(pixel_at(&c, a, a.w - 20, 30) ==
          gfx_premultiply(gfx_mix(t[KUI_C_SHARE_GROUND], blue, 0x58)), "its tint");
    CHECK(pixel_at(&c, a, 8, a.h - 6) == gfx_premultiply(blue) &&
          pixel_at(&c, a, a.w * 40 / 100 + 1, a.h - 6) != gfx_premultiply(blue),
          "how full: 40%% along the bottom");
    CHECK(pixel_at(&c, a, 2, a.h / 2) == gfx_premultiply(t[KUI_C_TEXT]) &&
          pixel_at(&c, a, 0, a.h / 2) != gfx_premultiply(t[KUI_C_TEXT]),
          "chosen: outlined 2 inside its edge");
    CHECK(pixel_at(&c, b, b.w / 2, 1) == gfx_premultiply(t[KUI_C_ACCENT]),
          "no colour: the accent");
    bool hatch = false, ground = false;
    for (int32_t x = 0; x < f.w; x++) {
        uint32_t px = pixel_at(&c, f, x, f.h / 2);
        hatch |= px != gfx_premultiply(t[KUI_C_SHARE_FREE]);
        ground |= px == gfx_premultiply(t[KUI_C_SHARE_FREE]);
    }
    CHECK(hatch && ground, "free space: hatched");
    /* the bar's keys: an accent line 4 inside the chosen one, shown with
     * the keyboard (the toolkit's focus rule) */
    kui_act(ui, bar, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    share_view(ui, 0, 0, 3);
    kui_paint(ui, &c.s, false);
    CHECK(pixel_at(&c, a, 4, a.h / 2) == gfx_premultiply(t[KUI_C_ACCENT]), "the bar's keys");
    /* the pointer on a share: lighter */
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE, .x = b.x + 30,
                           .y = b.y + 30 };
    kui_event(ui, &e);
    share_view(ui, 0, 0, 3);
    kui_paint(ui, &c.s, false);
    CHECK(pixel_at(&c, b, b.w / 2, 30) ==
          gfx_premultiply(gfx_mix(t[KUI_C_SHARE_GROUND], t[KUI_C_ACCENT], 0x70)), "hot: lighter");
    free(c.pixels);

    /* no shares: free space and the placeholder */
    kui_begin(ui, 400, 200);
    kui_sharebar(ui, KUI_KEY("bar"), .width = KUI_FIXED(300), .height = KUI_FIXED(64),
                 .placeholder = "No partitions.");
    CHECK(kui_end(ui) == 0, "an empty bar");
    canvas_init(&c, 400, 200);
    kui_paint(ui, &c.s, true);
    struct gfx_rect e0 = rect_of(ui, kui_child_id(root_id(), kui_key("bar")));
    uint32_t text2 = 0;
    for (int32_t x = 100; x < 200 && text2 == 0; x++)
        for (int32_t y = 25; y < 40; y++) {
            uint32_t px = pixel_at(&c, e0, x, y);
            if (px == gfx_premultiply(t[KUI_C_TEXT_2]))
                text2 = px;
        }
    CHECK(e0.w == 300 && text2 != 0, "the placeholder, in the second grey");
    static char text[4096];
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "sharebar") != NULL, "an empty bar is in the meaning tree");

    /* squeezed (the fuzzer's find): a bar of no size, too narrow for its
     * gaps paints nothing outside itself - no band, no outline */
    kui_begin(ui, 400, 200);
    kui_column(ui, KUI_KEY("col"), .pad = KUI_EDGES(20)) {
        kui_sharebar(ui, KUI_KEY("bar"), .width = KUI_FIXED(0), .height = KUI_FIXED(0),
                     .gap = 3) {
            kui_share(ui, KUI_KEY("a"), .share = 1, .checked = true, .value = 1, .max = 1);
            kui_share(ui, KUI_KEY("b"), .share = 1);
            kui_share(ui, KUI_KEY("c"), .share = 1);
        }
    }
    CHECK(kui_end(ui) == 0, "a squeezed bar");
    gfx_clear(&c.s, 0);
    kui_paint(ui, &c.s, true);
    struct gfx_rect sq = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("col")),
                                                  kui_key("bar")));
    bool outside = false;
    uint32_t window_px = c.pixels[199 * 400 + 399];   /* the window's own colour */
    for (int32_t y = 0; y < 200; y++)
        for (int32_t x = 0; x < 400; x++)
            if (!gfx_rect_contains(sq, x, y) && c.pixels[y * 400 + x] != window_px)
                outside = true;
    CHECK(sq.h == 0 && !outside, "nothing painted outside a squeezed bar");
    free(c.pixels);
    kui_destroy(ui);
}

/* The tool button: "text + 40" wide; its icon a shape in its colour. */
/* K481: "always show the focus ring". A click normally hides the ring
 * (it is for keyboard use); with the setting on it stays. And the
 * painter helpers give a custom painter the toolkit's own font and
 * sizes at a scale. */
static void ring_frame(kui_ui *ui)
{
    kui_begin(ui, 300, 80);
    kui_row(ui, KUI_KEY("r")) {
        kui_button(ui, "One", KUI_KEY("one"), .msg = 1);
        kui_button(ui, "Two", KUI_KEY("two"), .msg = 2);
    }
    CHECK(kui_end(ui) == 0, "ring frame");
}

static void test_focus_always(const struct kui_theme *dark)
{
    kui_ui *on = new_ui(), *off = new_ui(), *keys = new_ui();
    kui_ui *all[3] = { on, off, keys };
    for (int i = 0; i < 3; i++) {
        kui_set_theme(all[i], dark);
        ring_frame(all[i]);
    }
    kui_set_focus_always(on, true);
    kui_id one = kui_child_id(kui_child_id(root_id(), kui_key("r")), kui_key("one"));
    struct gfx_rect r = rect_of(on, one);
    click(on, r);
    click(off, r);
    /* the same pointer story, then Tab and Shift+Tab back: the keyboard's way */
    click(keys, r);
    key(keys, KUI_KEY_TAB, 0);
    ring_frame(keys);
    key(keys, KUI_KEY_TAB, KUI_MOD_SHIFT);
    CHECK(kui_focused(on) == one && kui_focused(off) == one && kui_focused(keys) == one,
          "One has the focus in all three");
    for (int i = 0; i < 3; i++)
        ring_frame(all[i]);
    struct canvas a, b, c;
    canvas_init(&a, 300, 80);
    canvas_init(&b, 300, 80);
    canvas_init(&c, 300, 80);
    kui_paint(on, &a.s, true);
    kui_paint(off, &b.s, true);
    kui_paint(keys, &c.s, true);
    CHECK(memcmp(a.pixels, c.pixels, sizeof(uint32_t) * 300 * 80) == 0,
          "with the setting on, a click shows the ring as the keyboard does");
    CHECK(memcmp(b.pixels, c.pixels, sizeof(uint32_t) * 300 * 80) != 0,
          "with it off, a click hides the ring");
    /* turning it off again: the next click hides the ring */
    kui_set_focus_always(on, false);
    click(on, r);
    ring_frame(on);
    kui_paint(on, &a.s, true);
    CHECK(memcmp(a.pixels, b.pixels, sizeof(uint32_t) * 300 * 80) == 0,
          "off again: like never set");
    free(a.pixels);
    free(b.pixels);
    free(c.pixels);
    for (int i = 0; i < 3; i++)
        kui_destroy(all[i]);

    /* the painter helpers */
    for (uint32_t scale = 100; scale <= 200; scale += 25) {
        const struct gfx_font *f = kui_theme_font(dark, KUI_F_BODY, scale);
        int32_t want = (dark->font[KUI_F_BODY].size * (int32_t)scale + 50) / 100;
        CHECK(f == gfx_font_get(GFX_FONT_SANS, want), "body font at %u%%", scale);
        CHECK(kui_scaled(10, scale) == (10 * (int32_t)scale + 50) / 100, "10 points at %u%%", scale);
    }
    CHECK(kui_theme_font(NULL, KUI_F_BODY, 0) == kui_theme_font(kui_theme_builtin(), KUI_F_BODY, 100),
          "no theme, no scale: the builtin at 100%%");
    CHECK(kui_theme_color(dark, KUI_C_ACCENT) == dark->color[KUI_C_ACCENT], "a colour token");
    CHECK(kui_scaled(1 << 30, 400) <= (1 << 20), "clamped (KUI_PX_LIMIT)");
}

/* K481: an app follows the person's choices. */
static int follow_views, follow_msgs;
static uint32_t follow_week;
static void follow_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    follow_views++;
    follow_week = kui_get_choices(ui)->week_start;
    kui_button(ui, "OK", KUI_KEY("ok"), .msg = 1);
}
static void follow_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app;
    (void)state;
    (void)user;
    if (m->msg == 77 && m->source == KUI_SOURCE_PROGRAM)
        follow_msgs++;
}

static void test_follow(const struct kui_theme *dark, const struct kui_theme *light)
{
    const struct kui_choices *d = kui_get_choices(NULL);
    CHECK(d->dark && d->accent == 0 && d->scale == 100 && d->text_size == 100 &&
          d->week_start == 1 && d->date_format == KUI_DATE_DMY, "the default choices");
    struct kui_app_def def = { .size = sizeof def, .view = follow_view, .update = follow_update,
                               .choices_msg = 77 };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "an app");
    kui_app_frame(app, 300, 200);
    CHECK(follow_views == 1 && follow_week == 1, "first frame: Monday");
    struct kui_choices c = { .size = sizeof c, .dark = false, .accent = 5, .scale = 150,
                             .text_size = 125, .reduce_motion = true, .focus_always = true,
                             .week_start = 7, .date_format = KUI_DATE_YMD,
                             .temperature = KUI_TEMP_FAHRENHEIT };
    CHECK(kui_app_follow(app, &c, light) == 150, "followed at 150%%");
    CHECK(follow_msgs == 1, "update was told");
    kui_app_frame(app, 300, 200);
    CHECK(follow_views == 2 && follow_week == 7, "the view read Sunday");
    kui_ui *ui = kui_app_ui(app);
    const struct kui_theme *t = kui_get_theme(ui);
    struct kui_theme want = *light;
    kui_theme_set_accent(&want, 5, false);
    CHECK(t->color[KUI_C_ACCENT] == want.color[KUI_C_ACCENT] &&
          t->color[KUI_C_WINDOW] == light->color[KUI_C_WINDOW], "light, in green");
    kui_theme_set_text_size(&want, 125);
    for (int i = 0; i < KUI_FONT_COUNT; i++)
        CHECK(t->font[i].size == want.font[i].size && t->font[i].size >= light->font[i].size,
              "text at 125%%: font %d", i);
    CHECK(t->font[KUI_F_BODY].size > light->font[KUI_F_BODY].size, "bigger body text");
    for (int i = 0; i < KUI_MOTION_COUNT; i++)
        CHECK(t->motion[i] == 0, "no motion %d", i);
    CHECK(kui_scale(ui) == 150, "the scale");
    /* bad choices change nothing */
    struct kui_choices bad = c;
    bad.accent = KUI_ACCENT_COUNT;
    CHECK(kui_app_follow(app, &bad, dark) == -EINVAL && kui_scale(ui) == 150 &&
          follow_msgs == 1, "a bad accent: refused");
    bad = c;
    bad.size = 4;
    CHECK(kui_app_follow(app, &bad, dark) == -EINVAL, "a bad size: refused");
    kui_app_destroy(app);

    /* an app with its own theme and scale keeps them; help with reading
     * still applies */
    struct kui_theme own = *dark;
    own.color[KUI_C_ACCENT] = 0xFF123456u;
    def.theme = &own;
    def.scale = 125;
    CHECK(kui_app_create(&def, &app) == 0, "an app with its own look");
    CHECK(kui_app_follow(app, &c, light) == 125, "its own scale");
    t = kui_get_theme(kui_app_ui(app));
    CHECK(t->color[KUI_C_ACCENT] == 0xFF123456u && t->color[KUI_C_WINDOW] == dark->color[KUI_C_WINDOW],
          "its own colours");
    CHECK(t->font[KUI_F_BODY].size > dark->font[KUI_F_BODY].size && t->motion[0] == 0,
          "but the person's text size and motion");
    kui_app_destroy(app);
}

/* ------------------------------------------- high contrast (1.5, TK9) -- */

static int32_t node_of(kui_ui *ui, kui_id id)
{
    for (uint32_t i = 0; i < ui->node_count; i++)
        if (ui->nodes[i].id == id && ui->nodes[i].part == NULL)
            return (int32_t)i;
    return KUI_NONE;
}

/* The template part of control c that a property binds to, or -1. */
static int32_t part_binding(kui_ui *ui, int32_t c, uint32_t prop_bit, uint8_t kind)
{
    for (uint32_t i = 0; i < ui->node_count; i++)
        if (ui->nodes[i].owner == c && ui->nodes[i].part != NULL &&
            (ui->nodes[i].part->bind & prop_bit) && (kind == 0 || ui->nodes[i].kind == kind))
            return (int32_t)i;
    return KUI_NONE;
}

static void contrast_scene(kui_ui *ui)
{
    static const uint32_t wells[] = { 0xFFFF0000u, 0xFF00FF00u };
    kui_begin(ui, 400, 360);
    kui_column(ui, KUI_KEY("col"), .width = KUI_GROW, .gap = 4) {
        kui_box(ui, KUI_KEY("red"), .width = KUI_FIXED(40), .height = KUI_FIXED(10),
                .background = KUI_ARGB(0xFFFF0000u), .border = KUI_ARGB(0xFF00FF00u));
        kui_box(ui, KUI_KEY("kept"), .width = KUI_FIXED(40), .height = KUI_FIXED(10),
                .background = KUI_ARGB(0xFFFF0000u), .flags = KUI_CONTENT_COLORS);
        kui_box(ui, KUI_KEY("clear"), .width = KUI_FIXED(40), .height = KUI_FIXED(10),
                .background = KUI_ARGB(0x00FF0000u));
        kui_text(ui, "ink", KUI_KEY("ink"), .color = KUI_ARGB(0xFF102030u));
        kui_text(ui, "token", KUI_KEY("token"), .color = KUI_TOKEN(KUI_C_LINK));
        kui_button(ui, "Warm", KUI_KEY("warm"), .background = KUI_ARGB(0xFFFFD000u));
        kui_button(ui, "Off", KUI_KEY("off"), .variant = KUI_BUTTON_PRIMARY,
                   .flags = KUI_DISABLED);
        kui_colours(ui, kui_key("wells"), wells, 2, 0, 9, 0);
        struct kui_range in;
        kui_list(ui, in, KUI_KEY("list"), .width = KUI_GROW, .height = KUI_FIXED(60),
                 .count = 2, .value = 1, .msg = 1)
            for (uint32_t i = in.first; i < in.first + in.count; i++)
                kui_item(ui, .value = (int32_t)i, KUI_KEY_N("i", i), .checked = i == 1)
                    kui_text(ui, "row", KUI_KEY("label"));
        kui_field(ui, "typed", KUI_KEY("field"));
        kui_sharebar(ui, KUI_KEY("bar"), .width = KUI_GROW, .height = KUI_FIXED(20)) {
            kui_share(ui, KUI_KEY_N("s", 0), .share = 1, .color = KUI_ARGB(0xFF3366CCu),
                      .name = "one");
            kui_share(ui, KUI_KEY_N("s", 1), .share = 1, .color = KUI_ARGB(0xFFCC8833u),
                      .name = "two");
        }
    }
    kui_end(ui);
}

static void test_high_contrast(const struct kui_theme *dark)
{
    const struct kui_theme *hc = kui_theme_builtin_high_contrast();
    CHECK(kui_version_minor() >= 5, "1.5");

    /* the choices: 1.0's shorter struct still taken, as off */
    kui_ui *ui = new_ui();
    struct kui_choices c = *kui_get_choices(NULL);
    CHECK(c.size == sizeof c && !c.high_contrast, "the defaults: off");
    c.high_contrast = true;
    c.size = (uint32_t)offsetof(struct kui_choices, high_contrast);
    CHECK(kui_set_choices(ui, &c) == 0 && !kui_get_choices(ui)->high_contrast &&
          kui_get_choices(ui)->size == sizeof c, "a 1.0 program's choices: high contrast off");
    c.size = (uint32_t)offsetof(struct kui_choices, high_contrast) + 1;
    CHECK(kui_set_choices(ui, &c) == -EINVAL, "a size between: refused");
    c.size = sizeof c;
    CHECK(kui_set_choices(ui, &c) == 0 && kui_get_choices(ui)->high_contrast, "1.5's: on");
    /* the person's need wins: only High contrast black's colours while it
     * is on, whatever theme the program sets (review: an app's own
     * "contrast = high" theme used to replace it) */
    CHECK(kui_high_contrast(ui) && kui_get_theme(ui)->color[KUI_C_WINDOW] ==
                                       hc->color[KUI_C_WINDOW],
          "drawn in high contrast as soon as the person turns it on");
    struct kui_theme big = *dark;
    big.size[0] = (uint16_t)(dark->size[0] + 3);
    kui_set_theme(ui, &big);
    CHECK(kui_high_contrast(ui) &&
          memcmp(kui_get_theme(ui)->color, hc->color, sizeof hc->color) == 0 &&
          kui_get_theme(ui)->size[0] == big.size[0],
          "another theme: its sizes, High contrast black's colours");
    struct kui_theme mine = *hc;
    mine.color[KUI_C_ACCENT] = 0xFF00FF00u;
    mine.color[KUI_C_WINDOW] = 0xFF202020u;
    kui_set_theme(ui, &mine);
    CHECK(memcmp(kui_get_theme(ui)->color, hc->color, sizeof hc->color) == 0,
          "an app's own high-contrast theme doesn't replace High contrast black");
    c.high_contrast = false;
    CHECK(kui_set_choices(ui, &c) == 0 &&
          kui_get_theme(ui)->color[KUI_C_ACCENT] == 0xFF00FF00u,
          "turned off: the program's own theme is back");
    char line[256];
    kui_begin(ui, 40, 20);
    kui_end(ui);
    kui_meaning(ui, line, sizeof line);
    CHECK(kui_high_contrast(ui) && strstr(line, "contrast=") == NULL,
          "an app's own contrast theme: the meaning line says nothing (not the person's)");
    kui_set_theme(ui, dark);
    c.high_contrast = true;
    CHECK(kui_set_choices(ui, &c) == 0 && kui_high_contrast(ui), "on again");

    /* forced colours */
    contrast_scene(ui);
    struct kui_visual v;
    kui_id col = kui_child_id(root_id(), kui_key("col"));
    int32_t red = node_of(ui, kui_child_id(col, kui_key("red")));
    kui__visual(ui, red, &v);
    CHECK(v.background == hc->color[KUI_C_WINDOW] && v.border == hc->color[KUI_C_CARD_BORDER],
          "a literal face and edge give way: %08x %08x", v.background, v.border);
    kui__visual(ui, node_of(ui, kui_child_id(col, kui_key("kept"))), &v);
    CHECK(v.background == 0xFFFF0000u, "KUI_CONTENT_COLORS keeps its colour");
    kui__visual(ui, node_of(ui, kui_child_id(col, kui_key("clear"))), &v);
    CHECK(v.background == 0x00FF0000u, "a clear colour stays clear");
    kui__visual(ui, node_of(ui, kui_child_id(col, kui_key("ink"))), &v);
    CHECK(v.color == hc->color[KUI_C_TEXT], "literal ink: the text colour (%08x)", v.color);
    kui__visual(ui, node_of(ui, kui_child_id(col, kui_key("token"))), &v);
    CHECK(v.color == hc->color[KUI_C_LINK], "a token's colour is the theme's");
    int32_t warm = node_of(ui, kui_child_id(col, kui_key("warm")));
    int32_t face = part_binding(ui, warm, KUI_PROP_BIT(KUI_PR_BACKGROUND), 0);
    CHECK(face != KUI_NONE, "the button's face");
    if (face != KUI_NONE) {
        kui__visual(ui, face, &v);
        CHECK(v.background == hc->color[KUI_C_WINDOW] && v.border == hc->color[KUI_C_CARD_BORDER],
              "a control whose face gave way gets an edge: %08x %08x", v.background, v.border);
    }
    int32_t off = node_of(ui, kui_child_id(col, kui_key("off")));
    face = part_binding(ui, off, KUI_PROP_BIT(KUI_PR_BACKGROUND), 0);
    int32_t label = part_binding(ui, off, KUI_PROP_BIT(KUI_PR_COLOR), KUI_TEXT);
    CHECK(face != KUI_NONE && label != KUI_NONE, "the disabled button's parts");
    if (face != KUI_NONE && label != KUI_NONE) {
        kui__visual(ui, face, &v);
        CHECK(v.background == 0 && v.border == hc->color[KUI_C_DISABLED],
              "disabled: no face, a green edge (%08x %08x)", v.background, v.border);
        kui__visual(ui, label, &v);
        CHECK(v.color == hc->color[KUI_C_DISABLED], "disabled: green text (%08x)", v.color);
    }
    /* the grounds kept in a pass are the ones worked out alone */
    uint32_t alone[512];
    uint32_t count = ui->node_count < 512 ? ui->node_count : 512;
    for (uint32_t i = 1; i < count; i++)
        alone[i] = kui__ground(ui, (int32_t)i);
    kui__ground_pass(ui);
    bool same = true;
    for (uint32_t i = count; i-- > 1;)  /* children first: no order is assumed */
        same &= kui__ground(ui, (int32_t)i) == alone[i];
    kui__ground_pass_end(ui);
    CHECK(same && count > 20, "kept grounds agree (%u elements)", count);
    /* swatches are content */
    bool well = false;
    for (uint32_t i = 0; i < ui->node_count; i++)
        if (ui->nodes[i].owner != KUI_NONE && ui->nodes[ui->nodes[i].owner].kind == KUI_SWATCH) {
            kui__visual(ui, (int32_t)i, &v);
            well |= v.background == 0xFFFF0000u || v.background == 0xFF00FF00u;
        }
    CHECK(well, "a swatch keeps its colour");
    /* a share's colour is its legend (review: Disks' partitions all grey) */
    kui_id bar = kui_child_id(col, kui_key("bar"));
    kui__visual(ui, node_of(ui, kui_child_id(bar, kui_key_n("s", 0))), &v);
    CHECK(v.color == 0xFF3366CCu, "a share keeps its colour (%08x)", v.color);
    kui__visual(ui, node_of(ui, kui_child_id(bar, kui_key_n("s", 1))), &v);
    CHECK(v.color == 0xFFCC8833u, "and the next its own (%08x)", v.color);
    /* text on the chosen row: black on the cyan */
    kui_id list = kui_child_id(col, kui_key("list"));
    int32_t row_label = node_of(ui, kui_child_id(kui_child_id(list, kui_key_n("i", 1)),
                                                 kui_key("label")));
    CHECK(row_label != KUI_NONE, "the chosen row's label");
    if (row_label != KUI_NONE) {
        kui__visual(ui, row_label, &v);
        CHECK(v.color == hc->color[KUI_C_ON_ACCENT] &&
              kui__ground(ui, row_label) == (hc->color[KUI_C_ROW_SELECTED] | 0xFF000000u),
              "the chosen row's text contrasts (%08x on %08x)", v.color,
              kui__ground(ui, row_label));
    }
    int32_t other = node_of(ui, kui_child_id(kui_child_id(list, kui_key_n("i", 0)),
                                             kui_key("label")));
    if (other != KUI_NONE) {
        kui__visual(ui, other, &v);
        CHECK(v.color == hc->color[KUI_C_TEXT], "another row's text stays white");
    }
    /* the ring: always shown, round a text box too (its template shows
     * focus by a line elsewhere) */
    kui_id field = kui_child_id(col, kui_key("field"));
    int32_t f = node_of(ui, field);
    CHECK(f != KUI_NONE && ui->nodes[f].ring == KUI_NONE && ui->nodes[f].ring_forced != KUI_NONE,
          "a text box: no ring of its own, one under high contrast");
    CHECK(kui_act(ui, field, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus the box");
    struct canvas cv;
    canvas_init(&cv, 400, 360);
    kui_paint(ui, &cv.s, true);
    struct gfx_rect fr = rect_of(ui, field);
    uint32_t ring = hc->color[KUI_C_FOCUS_RING] & 0xFFFFFFu;
    bool ringed = false;
    for (int32_t x = fr.x; x < fr.x + fr.w && !ringed; x++)
        for (int32_t dy = 1; dy <= 5 && fr.y - dy >= 0; dy++)
            ringed |= (cv.pixels[(fr.y - dy) * 400 + x] & 0xFFFFFFu) == ring;
    CHECK(ringed, "the focus ring round the text box");
    /* the caret on the cyan selection is black (review: white at 1.3:1) */
    key(ui, KUI_KEY_END, 0);
    key(ui, KUI_KEY_HOME, KUI_MOD_SHIFT);   /* chosen, the caret at its start */
    ui->caret_off = false;
    kui_paint(ui, &cv.s, true);
    int32_t box = node_of(ui, field);
    for (uint32_t i = 0; i < ui->node_count; i++)
        if (ui->nodes[i].owner == f && ui->nodes[i].kind == KUI_EDITOR)
            box = (int32_t)i;
    struct gfx_rect br = ui->nodes[box].r;
    uint32_t mid = cv.pixels[(br.y + br.h / 2) * 400 + br.x] & 0xFFFFFFu;
    CHECK(mid == (hc->color[KUI_C_ON_ACCENT] & 0xFFFFFFu),
          "the caret over the selection: black (%06x)", mid);
    char meaning[4096];
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, " contrast=high\n") != NULL, "the meaning tree says contrast=high");
    free(cv.pixels);
    kui_destroy(ui);

    /* the same scene in the dark theme: nothing forced */
    ui = new_ui();
    kui_set_theme(ui, dark);
    contrast_scene(ui);
    kui__visual(ui, node_of(ui, kui_child_id(col, kui_key("red"))), &v);
    CHECK(v.background == 0xFFFF0000u && v.border == 0xFF00FF00u, "dark: the app's own colours");
    kui__visual(ui, node_of(ui, kui_child_id(col, kui_key("ink"))), &v);
    CHECK(v.color == 0xFF102030u, "dark: the app's ink");
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "contrast=") == NULL, "dark: no contrast= in the meaning tree");
    kui_destroy(ui);

    /* kui_app_follow: high contrast over an app's own theme and the accent */
    struct kui_theme own = *dark;
    own.color[KUI_C_ACCENT] = 0xFF123456u;
    struct kui_app_def def = { .size = sizeof def, .view = follow_view, .update = follow_update,
                               .theme = &own };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "an app with its own look");
    struct kui_choices k = *kui_get_choices(NULL);
    k.accent = 3;
    k.text_size = 150;
    k.high_contrast = true;
    CHECK(kui_app_follow(app, &k, dark) == 100, "followed");
    const struct kui_theme *t = kui_get_theme(kui_app_ui(app));
    CHECK(kui_theme_is_high_contrast(t) && t->color[KUI_C_ACCENT] == hc->color[KUI_C_ACCENT] &&
          t->color[KUI_C_WINDOW] == hc->color[KUI_C_WINDOW], "high contrast over the app's look");
    CHECK(t->font[KUI_F_BODY].size > hc->font[KUI_F_BODY].size, "and the person's text size");
    CHECK(kui_app_ui(app)->focus_always, "the ring shows after clicks too");
    k.high_contrast = false;
    CHECK(kui_app_follow(app, &k, dark) == 100, "turned off");
    t = kui_get_theme(kui_app_ui(app));
    CHECK(!kui_theme_is_high_contrast(t) && t->color[KUI_C_ACCENT] == 0xFF123456u,
          "the app's own look is back");
    CHECK(!kui_app_ui(app)->focus_always, "the ring after clicks: the person's own choice again");
    kui_app_destroy(app);
}

/* K481: the system settings' sums (user/include/system_prefs.h), which
 * the desktop, Settings and kui_run share, and that they agree with the
 * toolkit's own names and numbers. */
static void test_system_prefs(void)
{
    for (uint32_t i = 0; i < SYSTEM_ACCENT_COUNT; i++)
        CHECK(strcmp(system_accent_names[i], kui_accent_name(i)) == 0, "accent %u's name", i);
    CHECK(SYSTEM_ACCENT_COUNT == KUI_ACCENT_COUNT && (int)SYSTEM_DATE_YMD == (int)KUI_DATE_YMD &&
          (int)SYSTEM_DATE_MDY == (int)KUI_DATE_MDY &&
          (int)SYSTEM_TEMP_FAHRENHEIT == (int)KUI_TEMP_FAHRENHEIT,
          "the same numbers");
    CHECK(system_prefs_find(system_theme_names, 3, "auto") == 2 &&
          system_prefs_find(system_theme_names, 3, "autox") == -1 &&
          system_prefs_find(system_theme_names, 3, "") == -1 &&
          system_prefs_find(system_theme_names, 3, NULL) == -1, "names");
    CHECK(system_prefs_scale(175) == 175 && system_prefs_scale(160) == 100 &&
          system_prefs_scale(225) == 100 && system_prefs_scale(-25) == 100, "scales");
    CHECK(system_prefs_text_size(150) == 150 && system_prefs_text_size(175) == 100, "text sizes");
    CHECK(system_prefs_hour(23, 7) == 23 && system_prefs_hour(24, 7) == 7 &&
          system_prefs_hour(-1, 19) == 19, "hours");
    /* automatic: light 7..19, dark otherwise; equal hours: always dark;
     * light over midnight works too */
    CHECK(system_prefs_auto_dark(7, 19, 6) && !system_prefs_auto_dark(7, 19, 7) &&
          !system_prefs_auto_dark(7, 19, 18) && system_prefs_auto_dark(7, 19, 19), "7 to 19");
    for (unsigned h = 0; h < 24; h++)
        CHECK(system_prefs_auto_dark(8, 8, h), "the same hour twice: dark at %u", h);
    CHECK(!system_prefs_auto_dark(22, 6, 23) && !system_prefs_auto_dark(22, 6, 3) &&
          system_prefs_auto_dark(22, 6, 6) && system_prefs_auto_dark(22, 6, 12), "over midnight");
    struct system_prefs p;
    system_prefs_defaults(&p);
    struct system_choices c = { .serial = 9 };
    system_prefs_resolve(&p, 3, &c);
    CHECK(c.serial == 9 && c.dark == 1 && c.scale == 100 && c.week_start == 1 &&
          system_choices_valid(&c), "the defaults");
    p.theme = SYSTEM_THEME_AUTO;
    system_prefs_resolve(&p, 12, &c);
    CHECK(c.dark == 0, "auto at noon: light");
    p.theme = SYSTEM_THEME_LIGHT;
    system_prefs_resolve(&p, 23, &c);
    CHECK(c.dark == 0, "light at night: light");
    struct system_choices d;
    system_choices_defaults(&d);
    CHECK(!system_choices_same(&c, &d), "different");
    d.dark = 0;
    d.serial = 55;
    CHECK(system_choices_same(&c, &d), "the same, the serial aside");
    /* received choices are checked field by field */
    struct system_choices bad = d;
    bad.scale = 130;
    CHECK(!system_choices_valid(&bad), "a scale between steps");
    bad = d;
    bad.week_start = 3;
    CHECK(!system_choices_valid(&bad), "a week starting on Wednesday");
    bad = d;
    bad.reserved[2] = 1;
    CHECK(!system_choices_valid(&bad), "reserved not zero");
    bad = d;
    bad.accent = SYSTEM_ACCENT_COUNT;
    CHECK(!system_choices_valid(&bad), "an accent past the end");
    /* weeks */
    CHECK(system_weekday_column(1, 1) == 0 && system_weekday_column(7, 1) == 6 &&
          system_weekday_column(7, 7) == 0 && system_weekday_column(1, 7) == 1 &&
          system_weekday_column(6, 6) == 0 && system_weekday_column(5, 6) == 6, "columns");
    for (unsigned ws = 1; ws <= 7; ws++)
        for (unsigned col = 0; col < 7; col++)
            CHECK(system_weekday_column(system_column_weekday(col, ws), ws) == col,
                  "round trip %u %u", ws, col);
    /* temperatures, in tenths */
    CHECK(system_temperature_tenths(40000, SYSTEM_TEMP_CELSIUS) == 400 &&
          system_temperature_tenths(40000, SYSTEM_TEMP_FAHRENHEIT) == 1040 &&
          system_temperature_tenths(-40000, SYSTEM_TEMP_FAHRENHEIT) == -400 &&
          system_temperature_tenths(54550, SYSTEM_TEMP_CELSIUS) == 546, "temperatures");
    /* dates */
    char t[64];
    system_date_text(t, sizeof t, SYSTEM_DATE_DMY, "Mon", 2026, 12, 21, "December", true);
    CHECK(strcmp(t, "Mon 21 December 2026") == 0, "dmy: %s", t);
    system_date_text(t, sizeof t, SYSTEM_DATE_MDY, "Mon", 2026, 12, 21, "December", true);
    CHECK(strcmp(t, "Mon, December 21, 2026") == 0, "mdy: %s", t);
    system_date_text(t, sizeof t, SYSTEM_DATE_YMD, NULL, 2026, 3, 5, "March", true);
    CHECK(strcmp(t, "2026-03-05") == 0, "ymd: %s", t);
    system_date_text(t, sizeof t, SYSTEM_DATE_YMD, NULL, 2026, 3, 5, "March", false);
    CHECK(strcmp(t, "03-05") == 0, "ymd without the year: %s", t);
    system_date_text(t, sizeof t, SYSTEM_DATE_MDY, NULL, 2026, 3, 5, "Mar", false);
    CHECK(strcmp(t, "Mar 5") == 0, "mdy short: %s", t);
    system_date_text(t, 6, SYSTEM_DATE_DMY, NULL, 2026, 12, 21, "December", true);
    CHECK(strcmp(t, "21 De") == 0, "cut to the buffer: %s", t);
}

/* 1.12: the bare text box (the Run box; owner, 29 December 2026): only the
 * parent's ground under it, at rest and focused (the plain one beside it
 * has a face); typing still works; high contrast rings it while focused
 * (TK9: the focus ring always shows); and KUI_MARK_TRANSFERS draws. */
static void bare_scene(kui_ui *ui, bool focus_bare)
{
    kui_begin(ui, 300, 120);
    kui_column(ui, KUI_KEY("col"), .width = KUI_GROW, .height = KUI_GROW, .gap = 10,
               .pad = KUI_EDGES(10), .background = KUI_TOKEN(KUI_C_DIALOG)) {
        kui_field(ui, "", KUI_KEY("bare"), .variant = KUI_FIELD_BARE, .msg = 1,
                  .width = KUI_FIXED(200), .name = "Bare");
        kui_field(ui, "", KUI_KEY("plain"), .msg = 2, .width = KUI_FIXED(200), .name = "Plain");
        kui_button(ui, "", KUI_KEY("tx"), .variant = KUI_BUTTON_ICON,
                   .mark = KUI_MARK_TRANSFERS, .name = "Open Transfers");
    }
    CHECK(kui_end(ui) == 0, "the bare field's scene");
    kui_id col = kui_child_id(root_id(), kui_key("col"));
    if (focus_bare)
        CHECK(kui_act(ui, kui_child_id(col, kui_key("bare")), KUI_ACT_FOCUS,
                      KUI_SOURCE_PROGRAM, 0) == 0, "the bare field takes the focus");
}

/* Pixels of r (and `margin` round it) that aren't `ground`, leaving out
 * the caret's columns (x 8-15 from r's left). */
static int off_ground(struct canvas *c, struct gfx_rect r, int32_t margin, uint32_t ground)
{
    int n = 0;
    for (int32_t y = r.y - margin; y < r.y + r.h + margin; y++)
        for (int32_t x = r.x - margin; x < r.x + r.w + margin; x++) {
            if (x >= r.x + 8 && x < r.x + 16 && y >= r.y && y < r.y + r.h)
                continue;
            if (x >= 0 && y >= 0 && x < c->s.width && y < c->s.height &&
                c->pixels[y * c->s.width + x] != ground)
                n++;
        }
    return n;
}

static void test_bare_field(const struct kui_theme *dark, const struct kui_theme *light)
{
    CHECK(kui_version_minor() >= 12, "1.12");
    CHECK(kui__template_check(kui_template_builtin(KUI_FIELD, KUI_FIELD_BARE)) == NULL &&
          kui_template_builtin(KUI_FIELD, KUI_FIELD_BARE) !=
              kui_template_builtin(KUI_FIELD, KUI_FIELD_PLAIN), "its own template, well formed");
    const struct kui_theme *themes[2] = { dark, light };
    for (int t = 0; t < 2; t++)
        for (int focus = 0; focus < 2; focus++) {
            kui_ui *ui = new_ui();
            kui_set_theme(ui, themes[t]);
            bare_scene(ui, focus);
            bare_scene(ui, focus);      /* the focus shown in the frame */
            kui_id col = kui_child_id(root_id(), kui_key("col"));
            struct gfx_rect bare = rect_of(ui, kui_child_id(col, kui_key("bare")));
            struct gfx_rect plain = rect_of(ui, kui_child_id(col, kui_key("plain")));
            struct canvas c;
            canvas_init(&c, 300, 120);
            kui_paint(ui, &c.s, true);
            uint32_t ground = gfx_premultiply(themes[t]->color[KUI_C_DIALOG]);
            CHECK(bare.w == 200 && bare.h > 20, "bare: placed " RECT_FMT, RECT_ARGS(bare));
            int off = off_ground(&c, bare, 3, ground);
            CHECK(off == 0, "%s, %s: nothing but the ground round and under the bare field "
                  "(%d pixels differ)", t ? "light" : "dark", focus ? "focused" : "at rest", off);
            CHECK(off_ground(&c, plain, 0, ground) > 100, "the plain one has its face");
            if (focus) {
                struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = "ok",
                                       .text_len = 2, .time_ms = 10 };
                kui_event(ui, &e);
                struct kui_msg m;
                bool typed = false;
                while (kui_message(ui, &m))
                    typed |= m.msg == 1 && m.text_len == 2 && memcmp(m.text, "ok", 2) == 0;
                CHECK(typed, "typing into the bare field sends its text");
            }
            free(c.pixels);
            kui_destroy(ui);
        }
    /* high contrast: the ring while focused, nothing at rest */
    for (int focus = 0; focus < 2; focus++) {
        kui_ui *ui = new_ui();
        struct kui_choices ch = *kui_get_choices(NULL);
        ch.high_contrast = true;
        CHECK(kui_set_choices(ui, &ch) == 0, "high contrast on");
        bare_scene(ui, focus);
        bare_scene(ui, focus);
        kui_id col = kui_child_id(root_id(), kui_key("col"));
        struct gfx_rect bare = rect_of(ui, kui_child_id(col, kui_key("bare")));
        struct canvas c;
        canvas_init(&c, 300, 120);
        kui_paint(ui, &c.s, true);
        uint32_t ground = gfx_premultiply(kui_get_theme(ui)->color[KUI_C_DIALOG]);
        int off = off_ground(&c, bare, 4, ground);
        CHECK(focus ? off > 100 : off == 0, "high contrast %s: %d pixels off the ground",
              focus ? "focused: the ring" : "at rest: nothing", off);
        if (!focus) {
            /* the Transfers mark: the text colour in the icon button */
            struct gfx_rect tx = rect_of(ui, kui_child_id(col, kui_key("tx")));
            CHECK(off_ground(&c, tx, 0, ground) > 10, "the Transfers mark draws");
        }
        free(c.pixels);
        kui_destroy(ui);
    }
}

static void test_tool_button(const struct kui_theme *dark)
{
    static uint32_t px[16 * 16];
    struct gfx_surface icon;
    gfx_surface_init(&icon, px, 16, 16, 16);
    gfx_clear(&icon, 0);
    gfx_fill_rect(&icon, gfx_rect_make(4, 4, 8, 8), 0xFFFFFFFFu);   /* a white square */
    kui_ui *ui = new_ui();
    kui_set_theme(ui, dark);
    kui_begin(ui, 400, 100);
    kui_row(ui, KUI_KEY("tools")) {
        kui_button(ui, "Delete", KUI_KEY("del"), .variant = KUI_BUTTON_TOOL, .image = &icon,
                   .color = KUI_ARGB(0xFFF28B8Bu), .msg = 1);
        kui_button(ui, "Check", KUI_KEY("chk"), .variant = KUI_BUTTON_TOOL, .image = &icon,
                   .msg = 2);
        kui_button(ui, "Create", KUI_KEY("new"), .variant = KUI_BUTTON_TOOL, .image = &icon,
                   .color = KUI_ARGB(0xFFF28B8Bu), .flags = KUI_DISABLED, .msg = 3);
        kui_button(ui, "Mark", KUI_KEY("mrk"), .variant = KUI_BUTTON_TOOL,
                   .mark = KUI_MARK_CHECK, .msg = 4);
    }
    CHECK(kui_end(ui) == 0, "tool buttons");
    kui_id tools = kui_child_id(root_id(), kui_key("tools"));
    struct gfx_rect del = rect_of(ui, kui_child_id(tools, kui_key("del")));
    struct gfx_rect chk = rect_of(ui, kui_child_id(tools, kui_key("chk")));
    struct gfx_rect off = rect_of(ui, kui_child_id(tools, kui_key("new")));
    const struct gfx_font *body = gfx_font_get(GFX_FONT_SANS, dark->font[KUI_F_BODY].size);
    CHECK(del.w == gfx_text_width(body, "Delete") + 40 && del.h == 30,
          "text + 40 wide, 30 tall: " RECT_FMT, RECT_ARGS(del));
    struct canvas c;
    canvas_init(&c, 400, 100);
    kui_paint(ui, &c.s, true);
    const uint32_t *t = dark->color;
    /* the icon: 10 in, 7 down (16 in 30) */
    CHECK(pixel_at(&c, del, 10 + 8, 7 + 8) == gfx_premultiply(0xFFF28B8Bu), "its colour");
    CHECK(pixel_at(&c, chk, 10 + 8, 7 + 8) == gfx_premultiply(t[KUI_C_TEXT]),
          "no colour: the text's");
    CHECK(pixel_at(&c, off, 10 + 8, 7 + 8) == gfx_premultiply(t[KUI_C_DISABLED]),
          "disabled: dimmed, whatever colour it was given");
    bool red_label = false;
    for (int32_t x = 32; x < del.w - 8; x++)
        for (int32_t y = 8; y < 22; y++)
            red_label |= pixel_at(&c, del, x, y) == gfx_premultiply(0xFFF28B8Bu);
    CHECK(!red_label, "the label keeps the text colour");
    free(c.pixels);
    kui_destroy(ui);
}

/* A list's .gap (TK4c): rows that many points apart, none after the last;
 * keys and the visible range step over the gaps. */
static void test_list_gap(void)
{
    kui_ui *ui = new_ui();
    struct kui_range in;
    for (int frame = 0; frame < 2; frame++) {       /* the second: the range is known */
        kui_begin(ui, 300, 200);
        kui_list(ui, in, KUI_KEY("disks"), .width = KUI_FIXED(240), .height = KUI_FIXED(130),
                 .count = 5, .item_height = 58, .gap = 4, .value = 0, .msg = 7)
            for (uint32_t i = in.first; i < in.first + in.count; i++)
                kui_item(ui, .value = (int32_t)i, KUI_KEY_N("d", i), .checked = i == 0)
                    kui_text(ui, "disk");
        CHECK(kui_end(ui) == 0, "a list with a gap");
    }
    kui_id list = kui_child_id(root_id(), kui_key("disks"));
    struct gfx_rect a = rect_of(ui, kui_child_id(list, kui_key_n("d", 0)));
    struct gfx_rect b = rect_of(ui, kui_child_id(list, kui_key_n("d", 1)));
    CHECK(a.h == 58 && b.y == a.y + 62, "58 tall, 62 apart (%d %d)", a.h, b.y - a.y);
    CHECK(in.first == 0 && in.count >= 3, "the range counts the gaps (%u)", in.count);
    struct kui_msg m;
    kui_act(ui, list, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    CHECK((key(ui, KUI_KEY_END, 0) & KUI_HANDLED) && kui_message(ui, &m) && m.value == 4,
          "End: the last");
    kui_begin(ui, 300, 200);
    kui_list(ui, in, KUI_KEY("disks"), .width = KUI_FIXED(240), .height = KUI_FIXED(130),
             .count = 5, .item_height = 58, .gap = 4, .value = 4, .msg = 7)
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("d", i), .checked = i == 4)
                kui_text(ui, "disk");
    CHECK(kui_end(ui) == 0, "scrolled to the last");
    kui_begin(ui, 300, 200);
    kui_list(ui, in, KUI_KEY("disks"), .width = KUI_FIXED(240), .height = KUI_FIXED(130),
             .count = 5, .item_height = 58, .gap = 4, .value = 4, .msg = 7)
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("d", i), .checked = i == 4)
                kui_text(ui, "disk");
    CHECK(kui_end(ui) == 0, "again");
    struct gfx_rect l = rect_of(ui, list);
    struct gfx_rect e = rect_of(ui, kui_child_id(list, kui_key_n("d", 4)));
    CHECK(e.y + e.h == l.y + l.h, "the last row's bottom at the list's (no gap after it): "
          "%d vs %d", e.y + e.h, l.y + l.h);
    /* a page is the rows that fit by the item plus its gap, less one kept in view
       (a 240 list: 3 - 1 with the gap, 4 - 1 without it) */
    for (int frame = 0; frame < 2; frame++) {
        kui_begin(ui, 300, 400);
        kui_list(ui, in, KUI_KEY("disks"), .width = KUI_FIXED(240), .height = KUI_FIXED(240),
                 .count = 9, .item_height = 58, .gap = 4, .value = 8, .msg = 7)
            for (uint32_t i = in.first; i < in.first + in.count; i++)
                kui_item(ui, .value = (int32_t)i, KUI_KEY_N("d", i), .checked = i == 8)
                    kui_text(ui, "disk");
        CHECK(kui_end(ui) == 0, "a taller list");
    }
    while (kui_message(ui, &m)) {}
    CHECK((key(ui, KUI_KEY_PAGE_UP, 0) & KUI_HANDLED) && kui_message(ui, &m) && m.value == 6,
          "Page Up: two rows, not three (%lld)", (long long)m.value);
    kui_destroy(ui);
}

static bool read_theme(const char *path, struct kui_theme *out)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        perror(path);
        return false;
    }
    static char text[KUI_THEME_FILE_MAX + 1];
    size_t n = fread(text, 1, sizeof text, f);
    fclose(f);
    struct kui_theme_error err;
    if (kui_theme_parse(text, n, NULL, out, &err) != 0) {
        fprintf(stderr, "%s: line %u: %s\n", path, err.line, err.message);
        return false;
    }
    return true;
}


/* K522: a password's text, copied into the frame's text space, is wiped
 * when that frame is given up - at the next kui_begin (also after a
 * failed frame) and at kui_destroy - and only the passwords' bytes. */
static const char secret[] = "Hunter2-K522-root";
static bool secret_left;

static bool text_has(const char *text, uint32_t size, const char *what)
{
    return memmem(text, size, what, strlen(what)) != NULL;
}

static void look_at_freed_text(const char *text, uint32_t size)
{
    secret_left = text_has(text, size, secret);
}

static void test_password_wipe(void)
{
    kui_ui *ui = new_ui();
    uint32_t size = ui->text_bytes + 1;
    kui_begin(ui, 300, 100);
    kui_column(ui) {
        kui_text(ui, "Root password");
        kui_password(ui, secret, KUI_KEY("pw"));
        kui_text(ui, "after");
    }
    CHECK(kui_end(ui) == 0, "password frame");
    CHECK(text_has(ui->text, size, secret), "the password is in the frame (the test's premise)");
    CHECK(ui->secret_hi > ui->secret_lo, "the password's span is noted");
    /* the box goes: the next frame wipes the last one's password */
    kui_begin(ui, 300, 100);
    CHECK(!text_has(ui->text, size, secret), "password left after kui_begin");
    CHECK(ui->secret_hi == 0, "span cleared");
    kui_text(ui, "Root password");
    CHECK(kui_end(ui) == 0, "frame without the box");
    CHECK(!text_has(ui->text, size, secret), "password back without a box");
    /* two boxes; then a frame that fails: the next begin still wipes */
    kui_begin(ui, 300, 100);
    kui_column(ui) {
        kui_password(ui, "first-secret-A", KUI_KEY("a"));
        kui_text(ui, "between");
        kui_password(ui, secret, KUI_KEY("b"));
    }
    CHECK(kui_end(ui) == 0, "two boxes");
    kui_begin(ui, 300, 100);
    kui_close(ui);                              /* a close without an open */
    CHECK(kui_end(ui) == -EINVAL, "failed frame");
    kui_begin(ui, 300, 100);
    CHECK(!text_has(ui->text, size, secret) && !text_has(ui->text, size, "first-secret-A"),
          "passwords left after a failed frame");
    kui_end(ui);
    /* only the passwords' span: other text of the frame is not touched
     * before kui_begin resets it (the wipe is not a full clear) */
    kui_begin(ui, 300, 100);
    kui_column(ui) {
        kui_text(ui, "label-before");
        kui_password(ui, secret, KUI_KEY("pw"));
    }
    kui_end(ui);
    CHECK(ui->secret_lo > 0 && text_has(ui->text, ui->secret_lo, "label-before"),
          "the label lies before the password's span");
    /* destroy with a password showing: wiped before the free */
    kui__test_text_freed = look_at_freed_text;
    secret_left = true;
    kui_destroy(ui);
    kui__test_text_freed = NULL;
    CHECK(!secret_left, "password left in freed frame text");
}

/* 1.1 (TK7): what an app asks of its window, kept headless and read back
 * (kui_run carries it out), and the messages the runner hands in. */
struct asks_state { uint32_t count, msg, what, source; int64_t value, last; int32_t x; };
static void asks_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_column(ui) {
        kui_button(ui, "Painted field", KUI_KEY("b"), .msg = 1, .cursor = KUI_CURSOR_TEXT);
        kui_button(ui, "Odd", KUI_KEY("odd"), .msg = 2, .cursor = 200);
    }
}
static void asks_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app;
    (void)user;
    struct asks_state *s = state;
    s->count++;
    s->msg = m->msg;
    s->what = m->what;
    s->source = m->source;
    s->value = m->value;
    s->last = m->last;
    s->x = m->x;
}

/* 1.1, for Search: a list item chosen by the program (or an agent)
 * comes into sight, as the keys bring it; a double-click on a splitter
 * asks the program to fit the column (KUI_WHAT_ACTIVATE). */
static uint32_t reveal_pick = 0;
static void reveal_frame(kui_ui *ui, struct kui_range *seen)
{
    kui_begin(ui, 300, 200);
    kui_column(ui, KUI_KEY("c"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_row(ui, KUI_KEY("h"), .width = KUI_GROW, .height = KUI_FIXED(24)) {
            kui_header(ui, "Name", KUI_KEY("name"), .width = KUI_FIXED(120), .msg = 5);
            kui_splitter(ui, KUI_KEY("edge"), .value = 120, .msg = 6);
            kui_header(ui, "Size", KUI_KEY("size"), .width = KUI_GROW, .msg = 7);
        }
        struct kui_range in;
        kui_list(ui, in, KUI_KEY("l"), .width = KUI_GROW, .height = KUI_GROW, .count = 500,
                 .item_height = 20, .value = (int32_t)reveal_pick, .msg = 4) {
            *seen = in;
            for (uint32_t i = in.first; i < in.first + in.count; i++)
                kui_item(ui, .value = (int32_t)i, KUI_KEY_N("item", i))
                    kui_text(ui, "row");
        }
    }
    kui_end(ui);
}

static void test_search_needs(void)
{
    kui_ui *ui = NULL;
    struct kui_config config = { .size = sizeof config };
    CHECK(kui_create(&config, &ui) == 0, "search needs: kui_create");
    struct kui_range seen = { 0 };
    reveal_frame(ui, &seen);
    CHECK(seen.first == 0 && seen.count < 20, "the top rows in sight: %u+%u", seen.first,
          seen.count);
    kui_id root = kui_child_id(0, kui_key("kui-root"));
    kui_id c = kui_child_id(root, kui_key("c"));
    kui_id list = kui_child_id(c, kui_key("l"));
    CHECK(kui_act_value(ui, list, 300, KUI_SOURCE_PROGRAM, 0) == 0, "choose row 300");
    struct kui_msg m;
    CHECK(kui_message(ui, &m) && m.msg == 4 && m.value == 300, "its message");
    reveal_pick = 300;
    reveal_frame(ui, &seen);
    CHECK(seen.first <= 300 && seen.first + seen.count > 300, "row 300 in sight: %u+%u",
          seen.first, seen.count);
    CHECK(kui_act_value(ui, list, 2, KUI_SOURCE_AGENT, 3) == 0 && kui_message(ui, &m) &&
          m.value == 2 && m.source == KUI_SOURCE_AGENT, "an agent goes back to row 2");
    reveal_pick = 2;
    reveal_frame(ui, &seen);
    CHECK(seen.first <= 2, "row 2 in sight again: %u", seen.first);

    /* the splitter: one press nothing; two quick ones, a fit */
    struct gfx_rect edge;
    CHECK(kui_rect_of(ui, kui_child_id(kui_child_id(c, kui_key("h")), kui_key("edge")), &edge),
          "the splitter is there");
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE,
                           .x = edge.x + edge.w / 2, .y = edge.y + edge.h / 2, .time_ms = 1000 };
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_DOWN;
    e.button = 1;
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    bool any = false;
    while (kui_message(ui, &m))
        any = true;
    CHECK(!any, "one press, no move: nothing sent");
    e.time_ms = 1200;
    e.kind = KUI_EV_POINTER_DOWN;
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    CHECK(kui_message(ui, &m) && m.msg == 6 && m.what == KUI_WHAT_ACTIVATE && m.value == 120 &&
          m.source == KUI_SOURCE_PERSON, "a double-click: fit (what %u value %lld)", m.what,
          (long long)m.value);
    CHECK(!kui_message(ui, &m), "and nothing else");
    kui_destroy(ui);

    /* a field: Ctrl+Enter says Ctrl; Ctrl+C with nothing chosen, or with
     * Shift, is the program's */
    CHECK(kui_create(&config, &ui) == 0, "search needs: a field");
    for (int pass = 0; pass < 2; pass++) {
        kui_begin(ui, 300, 60);
        kui_field(ui, "report", KUI_KEY("q"), .variant = KUI_FIELD_SEARCH, .msg = 8);
        kui_end(ui);
    }
    kui_id q = kui_child_id(root, kui_key("q"));
    CHECK(kui_act(ui, q, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0) == 0, "focus the field");
    while (kui_message(ui, &m))
        ;
    CHECK(key(ui, KUI_KEY_ENTER, KUI_MOD_CTRL) & KUI_HANDLED, "Ctrl+Enter submits");
    CHECK(kui_message(ui, &m) && m.msg == 8 && m.value == KUI_EDIT_SUBMIT &&
          m.modifiers == KUI_MOD_CTRL, "... with Ctrl in the message (%u)", m.modifiers);
    CHECK(key(ui, KUI_KEY_ENTER, 0) & KUI_HANDLED, "Enter submits");
    CHECK(kui_message(ui, &m) && m.value == KUI_EDIT_SUBMIT && m.modifiers == 0, "... plain");
    CHECK(!(key(ui, 'c', KUI_MOD_CTRL) & KUI_HANDLED), "Ctrl+C, nothing chosen: the program's");
    CHECK(!(key(ui, 'c', KUI_MOD_CTRL | KUI_MOD_SHIFT) & KUI_HANDLED), "Ctrl+Shift+C too");
    CHECK(key(ui, 'a', KUI_MOD_CTRL) & KUI_HANDLED, "Ctrl+A chooses the text");
    CHECK(key(ui, 'c', KUI_MOD_CTRL) & KUI_HANDLED, "Ctrl+C with a choice: the field copies");
    CHECK(!(key(ui, KUI_KEY_DOWN, 0) & KUI_HANDLED) && !(key(ui, KUI_KEY_PAGE_DOWN, 0) & KUI_HANDLED),
          "Down and Page Down: the program's");
    kui_destroy(ui);
}

/* 1.1 (TK7, Notepad): the program puts a field's selection; a tracked
 * element's wheel says its own modifiers and a sideways wheel; Left and
 * Right in a menu of the menu bar open the next menu. */
static const char *np_field_text = "hello w\xC3\xB6rld";
static int np_open;                     /* the menu down: title 0..2, -1 none */

static void np_frame(kui_ui *ui)
{
    kui_begin(ui, 400, 300);
    kui_column(ui, KUI_KEY("w"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_menubar(ui, KUI_KEY("bar")) {
            kui_menu_title(ui, "&File", KUI_KEY_N("t", 0), .msg = 11, .checked = np_open == 0);
            kui_menu_title(ui, "&Edit", KUI_KEY_N("t", 1), .msg = 11, .checked = np_open == 1);
            kui_menu_title(ui, "&View", KUI_KEY_N("t", 2), .msg = 11, .checked = np_open == 2);
        }
        kui_field(ui, np_field_text, KUI_KEY("f"), .msg = 12, .width = KUI_FIXED(200));
        kui_button(ui, "Go", KUI_KEY("b"), .msg = 13);
        kui_custom(ui, KUI_KEY("ed"), .msg = 14, .flags = KUI_TRACK | KUI_SIDEWAYS_WHEEL,
                   .width = KUI_GROW, .height = KUI_GROW);
        kui_custom(ui, KUI_KEY("old"), .msg = 17, .flags = KUI_TRACK, .width = KUI_GROW,
                   .height = KUI_FIXED(40));
        kui_scroll(ui, KUI_KEY("s"), .width = KUI_GROW, .height = KUI_FIXED(40))
            for (int i = 0; i < 10; i++)
                kui_textf(ui, KUI_P(.key = kui_key_n("r", (uint64_t)i)), "row %d", i);
    }
    if (np_open >= 0) {
        kui_id title = kui_child_id(kui_child_id(kui_child_id(root_id(), kui_key("w")),
                                                 kui_key("bar")),
                                    kui_key_n("t", (uint64_t)np_open));
        kui_menu(ui, .key = kui_key_n("menu", (uint64_t)np_open), .anchor = title, .msg = 15) {
            kui_menu_item(ui, "One", KUI_KEY("one"), .msg = 16);
            kui_menu_item(ui, "Two", KUI_KEY("two"), .msg = 16);
        }
    }
    kui_end(ui);
}

/* Kovalen Look (K570): the panel shows the window's menu bar. The bar's
 * titles are listed as the runner publishes them; hosted, the bar takes
 * no room, a title the panel clicks is pressed as the person's and its
 * menu hangs at the panel's x and top; -1 closes the menus; nonsense is
 * refused; and the bar comes back when the window leaves the look. */
static void test_kovalen_look(void)
{
    kui_ui *ui = NULL;
    struct kui_config config = { .size = sizeof config };
    CHECK(kui_create(&config, &ui) == 0, "look: kui_create");
    np_open = -1;
    np_frame(ui);
    np_frame(ui);
    kui_id w = kui_child_id(root_id(), kui_key("w"));
    kui_id f = kui_child_id(w, kui_key("f"));
    kui_id bar = kui_child_id(w, kui_key("bar"));
    struct kui__bar_title t[KUI__BAR_MAX];
    struct kui_msg m;
    CHECK(kui__menubar(ui, t) == 3, "look: three titles");
    CHECK(t[0].len == 4 && memcmp(t[0].text, "File", 4) == 0 && t[0].access_at == 0 &&
          t[0].enabled && !t[0].open && !t[0].focused, "look: File, its F the access key");
    CHECK(t[2].len == 4 && memcmp(t[2].text, "View", 4) == 0, "look: in order");
    struct gfx_rect before, after, menu;
    CHECK(kui_rect_of(ui, f, &before), "look: the field is there");

    const int32_t x[3] = { 100, 150, 200 };
    kui__menubar_host(ui, 3, x, 5);
    np_frame(ui);
    CHECK(kui_rect_of(ui, f, &after) && after.y < before.y,
          "look: hosted, the bar takes no room (the field moved up)");
    CHECK(!kui__menubar_open(ui, 3) && !kui__menubar_open(ui, -2), "look: no such title");
    CHECK(kui__menubar_open(ui, 1), "look: the panel opens Edit");
    CHECK(kui_message(ui, &m) && m.msg == 11 && m.source == KUI_SOURCE_PERSON &&
          m.element == kui_child_id(bar, kui_key_n("t", 1)),
          "look: ...as the person's press of the title");
    np_open = 1;
    np_frame(ui);
    CHECK(kui_rect_of(ui, kui_child_id(root_id(), kui_key_n("menu", 1)), &menu) &&
          menu.x == 150 && menu.y == 5, "look: its menu hangs at the panel's x and top");
    CHECK(kui__menubar(ui, t) == 3 && t[1].open && !t[0].open, "look: Edit is open");
    CHECK(!kui__menubar_open(ui, 1), "look: open already: nothing");
    CHECK(kui__menubar_open(ui, -1), "look: -1 closes the menus");
    CHECK(kui_message(ui, &m) && m.msg == 15, "look: ...with the menu's close message");
    np_open = -1;
    np_frame(ui);
    CHECK(!kui__menubar_open(ui, -1), "look: no menu open: nothing to close");
    /* the keys on the bar (F10): the panel is told which title has them */
    key(ui, KUI_KEY_F10, 0);
    np_frame(ui);
    CHECK(kui__menubar(ui, t) == 3 && t[0].focused && !t[1].focused,
          "look: F10 puts the keys on File (shown in the panel)");
    key(ui, KUI_KEY_ESCAPE, 0);
    np_frame(ui);
    kui__menubar_host(ui, 0, NULL, 0);
    np_frame(ui);
    CHECK(kui_rect_of(ui, f, &after) && after.y == before.y, "look: out of it, the bar is back");
    kui__menubar_host(ui, KUI__BAR_MAX + 1, x, 0);
    np_frame(ui);
    CHECK(kui_rect_of(ui, f, &after) && after.y == before.y && !kui__menubar_open(ui, 0),
          "look: too many titles: refused, the bar stays");
    kui_destroy(ui);
}

/* Two menu bars (a large app: the window's and a pane's). Only the first
 * goes to the panel (owner, 23 December 2026); the second stays in the
 * window, takes its room and opens its menus under its own titles. */
static int tb_open;                     /* the pane's menu down: 0, -1 none */

static void tb_frame(kui_ui *ui)
{
    kui_begin(ui, 400, 300);
    kui_column(ui, KUI_KEY("w"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_menubar(ui, KUI_KEY("bar")) {
            kui_menu_title(ui, "&File", KUI_KEY_N("t", 0), .msg = 11);
            kui_menu_title(ui, "&Edit", KUI_KEY_N("t", 1), .msg = 11);
        }
        kui_row(ui, KUI_KEY("pane"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_column(ui, KUI_KEY("tools"), .width = KUI_FIXED(150), .height = KUI_GROW) {
                kui_menubar(ui, KUI_KEY("bar2")) {
                    kui_menu_title(ui, "Layers", KUI_KEY_N("t", 0), .msg = 21,
                                   .checked = tb_open == 0);
                    kui_menu_title(ui, "Brushes", KUI_KEY_N("t", 1), .msg = 21);
                    kui_menu_title(ui, "Colours", KUI_KEY_N("t", 2), .msg = 21);
                }
                kui_text(ui, "tools", KUI_KEY("label"));
            }
        }
    }
    if (tb_open == 0) {
        kui_id title = kui_child_id(kui_child_id(kui_child_id(kui_child_id(kui_child_id(
            root_id(), kui_key("w")), kui_key("pane")), kui_key("tools")), kui_key("bar2")),
            kui_key_n("t", 0));
        kui_menu(ui, .key = kui_key("menu2"), .anchor = title, .msg = 22)
            kui_menu_item(ui, "New layer", KUI_KEY("one"), .msg = 23);
    }
    kui_end(ui);
}

static void test_kovalen_look_two_bars(void)
{
    kui_ui *ui = NULL;
    struct kui_config config = { .size = sizeof config };
    CHECK(kui_create(&config, &ui) == 0, "two bars: kui_create");
    tb_open = -1;
    tb_frame(ui);
    tb_frame(ui);
    kui_id tools = kui_child_id(kui_child_id(kui_child_id(root_id(), kui_key("w")),
                                             kui_key("pane")), kui_key("tools"));
    kui_id bar2 = kui_child_id(tools, kui_key("bar2"));
    kui_id label = kui_child_id(tools, kui_key("label"));
    struct kui__bar_title t[KUI__BAR_MAX];
    CHECK(kui__menubar(ui, t) == 2 && t[0].len == 4 && memcmp(t[0].text, "File", 4) == 0 &&
          t[1].len == 4 && memcmp(t[1].text, "Edit", 4) == 0,
          "two bars: the panel gets the first bar's two titles only");
    struct gfx_rect bar2_before, bar2_after, label_before, label_after, menu, title;
    CHECK(kui_rect_of(ui, bar2, &bar2_before) && kui_rect_of(ui, label, &label_before),
          "two bars: the pane's bar is there");

    const int32_t x[2] = { 100, 150 };
    kui__menubar_host(ui, 2, x, 5);
    tb_frame(ui);
    CHECK(kui_rect_of(ui, bar2, &bar2_after) && bar2_after.h == bar2_before.h &&
          bar2_after.h > 0 && kui_rect_of(ui, label, &label_after) &&
          label_after.y - bar2_after.y == label_before.y - bar2_before.y,
          "two bars: hosted, the pane's bar keeps its room (only the first went)");
    CHECK(kui__menubar(ui, t) == 2, "two bars: still two titles in the panel");
    CHECK(!kui__menubar_open(ui, 2), "two bars: the panel can't reach the pane's titles");
    tb_open = 0;
    tb_frame(ui);
    CHECK(kui_rect_of(ui, kui_child_id(root_id(), kui_key("menu2")), &menu) &&
          kui_rect_of(ui, kui_child_id(bar2, kui_key_n("t", 0)), &title) &&
          menu.x == title.x && menu.y >= title.y + title.h,
          "two bars: the pane's menu opens under its own title, in the window");
    CHECK(kui__menubar(ui, t) == 2 && !t[0].open && !t[1].open,
          "two bars: the pane's open menu isn't shown as open in the panel");
    kui_destroy(ui);
}

static void test_notepad_needs(void)
{
    kui_ui *ui = NULL;
    struct kui_config config = { .size = sizeof config };
    CHECK(kui_create(&config, &ui) == 0, "notepad needs: kui_create");
    np_open = -1;
    np_frame(ui);
    np_frame(ui);
    kui_id w = kui_child_id(root_id(), kui_key("w"));
    kui_id f = kui_child_id(w, kui_key("f"));
    struct kui_msg m;

    /* kui_text_select: typing replaces what the program selected */
    CHECK(kui_text_select(ui, kui_child_id(w, kui_key("nothing")), 0, 1) == 0,
          "select: not drawn yet - kept for the next frame (and dropped there)");
    CHECK(kui_text_select(ui, kui_child_id(w, kui_key("b")), 0, 1) == -ENOSYS,
          "select: a button has no text");
    CHECK(kui_act(ui, f, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0) == 0, "focus the field");
    CHECK(kui_text_select(ui, f, 0, 5) == 0, "select its first word");
    CHECK(kui_focused(ui) == f, "the keys stay in the field");
    type(ui, "J");
    CHECK(text_msg(ui, f, "J w\xC3\xB6rld", KUI_EDIT_CHANGED), "typing replaced the selection");
    np_field_text = "J w\xC3\xB6rld";
    np_frame(ui);
    CHECK(kui_text_select(ui, f, 4, 4) == 0, "a caret in the middle of a letter");
    type(ui, "X");
    CHECK(text_msg(ui, f, "J wX\xC3\xB6rld", KUI_EDIT_CHANGED), "...goes back to its start");
    np_field_text = "J wX\xC3\xB6rld";
    np_frame(ui);
    CHECK(kui_text_select(ui, f, 0, SIZE_MAX) == 0, "everything (SIZE_MAX: the end)");
    type(ui, "z");
    CHECK(text_msg(ui, f, "z", KUI_EDIT_CHANGED), "...all replaced");
    np_field_text = "z";
    np_frame(ui);

    /* the wheel over a tracked element: its own modifiers, and sideways */
    struct gfx_rect ed;
    CHECK(kui_rect_of(ui, kui_child_id(w, kui_key("ed")), &ed), "the custom element is there");
    int32_t x = ed.x + ed.w / 2, y = ed.y + ed.h / 2;
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE, .x = x, .y = y,
                           .time_ms = 100 };
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_DOWN;
    e.button = 1;
    e.modifiers = KUI_MOD_SHIFT;
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    while (kui_message(ui, &m))
        ;
    e = (struct kui_event){ .size = sizeof e, .kind = KUI_EV_WHEEL, .x = x, .y = y, .delta = -2,
                            .modifiers = KUI_MOD_CTRL, .time_ms = 200 };
    CHECK(kui_event(ui, &e) & KUI_HANDLED, "the wheel is the element's");
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_WHEEL && m.value == -2 && m.last == 0 &&
          m.modifiers == KUI_MOD_CTRL, "with the wheel's Ctrl, not the press's Shift (%u)",
          m.modifiers);
    e.button = KUI_WHEEL_SIDEWAYS;
    e.delta = 3;
    e.modifiers = 0;
    CHECK(kui_event(ui, &e) & KUI_HANDLED, "a sideways wheel too");
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_WHEEL && m.value == 3 &&
          m.last == KUI_WHEEL_SIDEWAYS && m.modifiers == 0, "...said as sideways");
    /* a 1.0 tracked element (no KUI_SIDEWAYS_WHEEL): a sideways wheel
     * never reaches it, an up-and-down one does */
    struct gfx_rect old_r;
    CHECK(kui_rect_of(ui, kui_child_id(w, kui_key("old")), &old_r), "the 1.0 element is there");
    e.x = old_r.x + 4;
    e.y = old_r.y + 4;
    CHECK(!(kui_event(ui, &e) & KUI_HANDLED), "a sideways wheel passes a 1.0 element by");
    CHECK(!kui_message(ui, &m), "...without a message");
    e.button = 0;
    CHECK(kui_event(ui, &e) & KUI_HANDLED, "the plain wheel is its own");
    CHECK(kui_message(ui, &m) && m.msg == 17 && m.what == KUI_WHAT_WHEEL && m.last == 0,
          "...said as up and down");
    e.button = KUI_WHEEL_SIDEWAYS;
    struct gfx_rect sc;
    CHECK(kui_rect_of(ui, kui_child_id(w, kui_key("s")), &sc), "the scroll area is there");
    e.x = sc.x + 4;
    e.y = sc.y + 4;
    CHECK(!(kui_event(ui, &e) & KUI_HANDLED), "a sideways wheel leaves kui's own scroll area");
    e.button = 0;
    CHECK(kui_event(ui, &e) & KUI_HANDLED, "the plain wheel scrolls it");
    e.button = 1;                       /* (1.0 programs: any button number) */
    e.delta = -3;
    CHECK(kui_event(ui, &e) & KUI_HANDLED, "a wheel with .button 1 is still up and down");
    while (kui_message(ui, &m))
        ;

    /* Right and Left in a menu bar's menu: the next title is pressed */
    np_open = 1;
    np_frame(ui);
    np_frame(ui);
    kui_id one = kui_child_id(kui_child_id(root_id(), kui_key_n("menu", 1)), kui_key("one"));
    CHECK(kui_focused(ui) == one, "the menu took the keys");
    CHECK(key(ui, KUI_KEY_RIGHT, 0) & KUI_HANDLED, "Right in the menu");
    kui_id bar = kui_child_id(w, kui_key("bar"));
    CHECK(kui_message(ui, &m) && m.msg == 11 && m.element == kui_child_id(bar, kui_key_n("t", 2))
          && m.value == 1, "...presses View to open it (%u %lld)", m.msg, (long long)m.value);
    CHECK(kui_focused(ui) == one, "the keys stay in the menu");
    np_open = 2;                        /* the program opens View's menu */
    np_frame(ui);
    np_frame(ui);
    kui_id f2 = kui_child_id(kui_child_id(root_id(), kui_key_n("menu", 2)), kui_key("one"));
    CHECK(kui_focused(ui) == f2, "View's menu took the keys");
    CHECK(key(ui, KUI_KEY_LEFT, 0) & KUI_HANDLED, "Left in the menu");
    CHECK(kui_message(ui, &m) && m.msg == 11 && m.element == kui_child_id(bar, kui_key_n("t", 1)),
          "...presses Edit");
    np_open = -1;                       /* closed: the keys back where they were */
    np_frame(ui);
    np_frame(ui);
    CHECK(kui_focused(ui) == f, "back in the field (not on a title)");
    np_open = 0;
    np_frame(ui);
    np_frame(ui);
    CHECK(key(ui, KUI_KEY_LEFT, 0) & KUI_HANDLED, "Left in the first menu");
    CHECK(!kui_message(ui, &m) || m.msg != 11, "...goes nowhere (no title before File)");
    np_open = -1;
    np_field_text = "hello w\xC3\xB6rld";
    kui_destroy(ui);

    /* a dialog's field, new: the program selects its text all, typing
     * replaces it (Notepad's Go to line) */
    CHECK(kui_create(&config, &ui) == 0, "notepad needs: kui_create 2");
    for (int round = 0; round < 3; round++) {
        kui_begin(ui, 400, 300);
        kui_column(ui, KUI_KEY("w"), .width = KUI_GROW, .height = KUI_GROW)
            kui_button(ui, "Go", KUI_KEY("b"), .msg = 13);
        kui_dialog_open(ui, KUI_P(.key = kui_key("d"), .msg = 20, .width = KUI_FIXED(300),
                                  .height = KUI_FIXED(200)), "Go to line");
        kui_field(ui, round == 2 ? "5" : "3", KUI_KEY("f"), .msg = 21, .width = KUI_GROW);
        kui_button(ui, "OK", KUI_KEY("ok"), .msg = 22);
        kui_close(ui);
        kui_end(ui);
        if (round == 0) {
            kui_id df = kui_child_id(kui_child_id(root_id(), kui_key("d")), kui_key("f"));
            CHECK(kui_act(ui, df, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0) == 0, "focus it");
            CHECK(kui_text_select(ui, df, 0, SIZE_MAX) == 0, "select it all");
        }
        if (round == 1) {
            kui_id df = kui_child_id(kui_child_id(root_id(), kui_key("d")), kui_key("f"));
            type(ui, "5");
            CHECK(text_msg(ui, df, "5", KUI_EDIT_CHANGED), "the dialog's field: replaced");
        }
    }
    kui_destroy(ui);
}

/* 1.1: several windows (Search's settings) - one state, one update, each
 * window its own elements and view; messages say which window; undo is
 * the app's; a closed window's memory goes outside any update. */
struct windows_state {
    bool     on;
    uint32_t opened, last_window, last_msg, last_what, count, closes;
};
static void windows_main_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_column(ui) {
        kui_button(ui, "Settings", KUI_KEY("open"), .msg = 1);
    }
}
static void windows_second_view(kui_ui *ui, const void *state, void *user)
{
    const struct windows_state *s = state;
    (void)user;
    kui_column(ui) {
        kui_switch(ui, "Hidden files", KUI_KEY("on"), .checked = s->on, .msg = 2);
        kui_button(ui, "Close", KUI_KEY("close"), .msg = 3);
    }
}
static void windows_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    struct windows_state *s = state;
    (void)user;
    s->count++;
    s->last_window = m->window;
    s->last_msg = m->msg;
    s->last_what = m->what;
    if (m->msg == 1) {
        struct kui_window_def def = { .size = sizeof def, .title = "Search settings",
                                      .width = 300, .height = 200, .view = windows_second_view,
                                      .close_msg = 4 };
        int id = kui_window_open(app, &def);
        s->opened = id > 0 ? (uint32_t)id : 0;
    } else if (m->msg == 2) {
        s->on = m->value != 0;
        kui_undoable(app);
    } else if (m->msg == 3 || m->msg == 4) {
        s->closes++;
        kui_window_close(app, m->window);
    }
}

static void test_several_windows(void)
{
    static struct windows_state s;
    memset(&s, 0, sizeof s);
    struct kui_app_def def = { .size = sizeof def, .title = "Search", .state = &s,
                               .state_size = sizeof s, .view = windows_main_view,
                               .update = windows_update, .minimize_msg = 9, .keys_msg = 5 };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "windows: kui_app_create");
    struct kui_event none = { .size = sizeof none };
    kui_app_frame(app, 300, 120);

    /* bad windows */
    struct kui_window_def bad = { .size = sizeof bad, .view = NULL };
    CHECK(kui_window_open(app, &bad) == -EINVAL, "a window without a view");
    bad.view = windows_second_view;
    bad.title = "two\nlines";
    CHECK(kui_window_open(app, &bad) == -EINVAL, "a bad title");
    bad.title = "x";
    bad.size = 4;
    CHECK(kui_window_open(app, &bad) == -EINVAL && kui_window_open(NULL, &bad) == -EINVAL,
          "a short def, no app");
    CHECK(!kui_window_is_open(app, 0) && kui_window_ui(app, 0) == kui_app_ui(app) &&
          kui_window_ui(app, 1) == NULL && kui_window_close(app, 1) == -ENOENT &&
          kui_window_frame(app, 1, 10, 10) == -ENOENT, "nothing open yet");

    /* the main window's button opens one (from inside update) */
    kui_id open = find_by_name(kui_app_ui(app), "button", "Settings");
    CHECK(open != 0 && kui_act(kui_app_ui(app), open, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0,
          "press Settings");
    kui_app_event(app, &none);
    uint32_t w = s.opened;
    CHECK(w == 1 && kui_window_is_open(app, w) && s.last_window == 0, "window 1 opened");
    struct kui__window_info info;
    CHECK(kui__app_window_info(app, 0, &info) && info.id == w && info.width == 300 &&
          info.height == 200 && strcmp(info.title, "Search settings") == 0 && !info.resizable,
          "the runner sees it");
    CHECK(kui_window_frame(app, w, 300, 200) == 0, "its first frame");

    /* its switch: the message says window 1; the main view is described again */
    kui_ui *ui = kui_window_ui(app, w);
    kui_id sw = find_by_name(ui, "switch", "Hidden files");
    CHECK(sw != 0 && find_by_name(kui_app_ui(app), "switch", "Hidden files") == 0,
          "each window its own elements");
    CHECK(kui_act(ui, sw, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == 0, "an agent flips it");
    kui_window_event(app, w, &none);
    CHECK(s.on && s.last_window == w && s.last_msg == 2, "its message, from window 1");
    CHECK(kui_app_frame(app, 300, 120) == 0 && kui_window_frame(app, w, 300, 200) == 0,
          "both described again");

    /* the app's undo, from the second window's keys */
    struct kui_event z = { .size = sizeof z, .kind = KUI_EV_KEY_DOWN, .key = 'z',
                           .modifiers = KUI_MOD_CTRL };
    kui_window_event(app, w, &z);
    CHECK(!s.on, "Ctrl+Z in window 1 undoes its change");
    struct kui_event esc = { .size = sizeof esc, .kind = KUI_EV_KEY_DOWN, .key = KUI_KEY_ESCAPE };
    kui_window_event(app, w, &esc);
    CHECK(s.last_msg == 5 && s.last_what == KUI_WHAT_KEY && s.last_window == w,
          "a key no element used: keys_msg, from window 1 (msg %u window %u)", s.last_msg,
          s.last_window);

    /* titles, front, and the person's choices reach it */
    CHECK(kui_window_set_title(app, w, "Settings - Search") == 0 &&
          kui__app_window_info(app, 0, &info) && strcmp(info.title, "Settings - Search") == 0 &&
          info.title_serial == 2, "a new title");
    CHECK(kui_window_set_title(app, w, "a\tb") == -EINVAL &&
          kui_window_set_title(app, 77, "x") == -ENOENT, "bad titles");
    CHECK(!kui__app_window_take_front(app, w) && kui_window_to_front(app, w) == 0 &&
          kui__app_window_take_front(app, w) && !kui__app_window_take_front(app, w),
          "to the front, once");
    struct kui_choices c = { .size = sizeof c, .dark = true, .scale = 150, .text_size = 100,
                             .week_start = 1 };
    CHECK(kui_app_follow(app, &c, NULL) == 150 && kui_scale(ui) == 150, "it follows the scale");

    /* the person closes it: its close_msg, then update closes it */
    kui_window_closed_by_person(app, w);
    CHECK(s.last_msg == 4 && s.last_what == KUI_WHAT_CLOSE && s.last_window == w &&
          !kui_window_is_open(app, w) && kui_window_ui(app, w) == NULL, "closed by the person");
    kui_window_event(app, w, &z);           /* nothing: it isn't open */
    kui_app_tick(app, 10);
    CHECK(!kui__app_window_info(app, 0, &info), "its slot freed on the tick");

    /* closed from its own button, inside the update taking its message */
    kui_act(kui_app_ui(app), open, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    kui_app_event(app, &none);
    w = s.opened;
    CHECK(w == 2, "a new number, never 1 again");
    kui_window_frame(app, w, 300, 200);
    ui = kui_window_ui(app, w);
    kui_act(ui, find_by_name(ui, "button", "Close"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    kui_window_event(app, w, &none);
    CHECK(!kui_window_is_open(app, w) && s.closes == 2, "its own Close button");
    kui_app_tick(app, 20);

    /* at most KUI_WINDOWS_MAX */
    struct kui_window_def plain = { .size = sizeof plain, .view = windows_second_view };
    for (int i = 0; i < KUI_WINDOWS_MAX; i++)
        CHECK(kui_window_open(app, &plain) > 0, "window %d", i);
    CHECK(kui_window_open(app, &plain) == -ENOSPC, "the limit");
    CHECK(kui__app_window_info(app, 1, &info) && info.width == 480 && info.height == 360,
          "the default size");
    kui_window_closed_by_person(app, info.id);   /* no close_msg: kui closes it */
    CHECK(!kui_window_is_open(app, info.id), "closed without a message");

    /* the main window hidden and shown; minimized */
    CHECK(kui_app_shown(app) && kui_app_show(app, false) == 0 && !kui_app_shown(app) &&
          kui_app_show(app, true) == 0 && kui_app_shown(app), "hidden, shown");
    CHECK(kui__app_minimized(app) && s.last_msg == 9 && s.last_what == KUI_WHAT_MINIMIZE &&
          s.last_window == 0, "minimized: its message");
    kui_app_destroy(app);                   /* with three windows open: freed */
}

/* 1.8: an on-screen keyboard's asks, headless: refused without
 * kui_keyboard_window, the keys queued in order up to KUI_KEYS_QUEUED and
 * handed over oldest first, the dock and a new size read back. */
static void test_keyboard_asks(void)
{
    static struct asks_state s;
    memset(&s, 0, sizeof s);
    struct kui_app_def def = { .size = sizeof def, .title = "Virtual Keyboard", .state = &s,
                               .view = asks_view, .update = asks_update };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "keyboard: kui_app_create");
    kui_app_frame(app, 300, 120);
    CHECK(kui_version_minor() >= 8, "1.8");
    CHECK(kui_key_send(app, 41, 1) == -EPERM && kui_dock(app, 300) == -EPERM,
          "not an on-screen keyboard: no keys, no dock");
    CHECK(kui_keyboard_window(NULL, 9) == -EINVAL && kui_keyboard_window(app, 0) == -EINVAL,
          "bad keyboard windows");
    CHECK(kui_keyboard_window(app, 9) == 0 && kui_app_keyboard_window(app) == 9, "its message");
    CHECK(kui_key_send(app, 0, 1) == -EINVAL && kui_key_send(app, 70000, 1) == -EINVAL &&
          kui_key_send(app, 41, 3) == -EINVAL && kui_key_send(NULL, 41, 1) == -EINVAL,
          "bad keys");
    struct kui_key_sent out[KUI_KEYS_QUEUED + 4];
    CHECK(kui_app_keys_take(app, out, KUI_KEYS_QUEUED) == 0, "none queued");
    for (uint32_t i = 0; i < KUI_KEYS_QUEUED; i++)
        CHECK(kui_key_send(app, 1 + i, i % 3) == 0, "key %u", (unsigned)i);
    CHECK(kui_key_send(app, 99, 1) == -EAGAIN, "the queue is full");
    CHECK(kui_app_keys_take(app, out, 10) == 10 && out[0].key == 1 && out[9].key == 10 &&
          out[9].action == 0, "the oldest first");
    CHECK(kui_key_send(app, 200, 2) == 0, "room again");
    size_t n = kui_app_keys_take(app, out, KUI_KEYS_QUEUED + 4);
    CHECK(n == KUI_KEYS_QUEUED - 9 && out[0].key == 11 && out[n - 1].key == 200 &&
          out[n - 1].action == 2, "in order round the ring: %zu", n);
    uint32_t serial = 7;
    CHECK(kui_app_dock(app, &serial) == 0 && serial == 0, "no dock");
    CHECK(kui_dock(app, -1) == -EINVAL && kui_dock(app, KUI_DOCK_MAX_POINTS + 1) == -EINVAL,
          "bad docks");
    CHECK(kui_dock(app, 300) == 0 && kui_dock(app, 300) == 0 &&
          kui_app_dock(app, &serial) == 300 && serial == 1, "docked once");
    CHECK(kui_dock(app, 0) == 0 && kui_app_dock(app, &serial) == 0 && serial == 2, "floating");
    int32_t w = 0, h = 0;
    CHECK(kui_resize(app, 0, 10) == -EINVAL && kui_resize(app, 10, KUI_SIZE_MAX_POINTS + 1) ==
          -EINVAL && kui_app_resize_asked(app, &w, &h) == 0, "bad sizes");
    CHECK(kui_resize(app, 900, 360) == 0 && kui_app_resize_asked(app, &w, &h) == 1 && w == 900 &&
          h == 360, "a new size asked");
    kui_app_destroy(app);
}

/* 1.13 (K786): kui_begin_move - only while update handles the person's
 * own left button on an element (DOWN or DRAG) of that window. */
static int begin_move_result;
static void move_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_custom(ui, KUI_KEY("grip"), .width = KUI_FIXED(40), .height = KUI_FIXED(20), .msg = 5,
               .flags = KUI_TRACK);
}
static void move_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    begin_move_result = kui_begin_move(app, m->window);
}
static void test_begin_move(void)
{
    static int st;
    struct kui_app_def def = { .size = sizeof def, .title = "Keys", .state = &st,
                               .view = move_view, .update = move_update };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "move: kui_app_create");
    kui_app_frame(app, 200, 100);
    CHECK(kui_version_minor() >= 13, "1.13");
    uint32_t window = 9;
    CHECK(kui_app_move_asked(app, &window) == 0 && window == 0, "nothing asked yet");
    CHECK(kui_begin_move(app, 0) == -EPERM, "outside update: refused");
    CHECK(kui_begin_move(app, 3) == -EINVAL && kui_begin_move(NULL, 0) == -EINVAL,
          "no such window");
    struct kui_msg m = { .size = sizeof m, .msg = 5, .source = KUI_SOURCE_PERSON,
                         .what = KUI_WHAT_DRAG, .button = 1 };
    CHECK(kui_app_deliver(app, &m) && begin_move_result == 0 &&
          kui_app_move_asked(app, &window) == 1 && window == 0,
          "the person's left drag: asked (%d)", begin_move_result);
    m.what = KUI_WHAT_DOWN;
    CHECK(kui_app_deliver(app, &m) && begin_move_result == 0 &&
          kui_app_move_asked(app, NULL) == 2, "a press too, asked again");
    struct kui_msg refused[] = {
        { .size = sizeof m, .msg = 5, .source = KUI_SOURCE_AGENT, .agent = 3,
          .what = KUI_WHAT_DRAG, .button = 1 },
        { .size = sizeof m, .msg = 5, .source = KUI_SOURCE_PROGRAM, .what = KUI_WHAT_DRAG,
          .button = 1 },
        { .size = sizeof m, .msg = 5, .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_DRAG,
          .button = 3 },
        { .size = sizeof m, .msg = 5, .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_UP,
          .button = 1 },
        { .size = sizeof m, .msg = 5, .source = KUI_SOURCE_PERSON, .what = KUI_WHAT_HOVER },
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++)
        CHECK(kui_app_deliver(app, &refused[i]) && begin_move_result == -EPERM &&
              kui_app_move_asked(app, NULL) == 2,
              "not the person's left button held (%zu): refused, nothing asked", i);
    kui_app_destroy(app);
}

/* 1.15 (audit 18 H1): kui_on_terminate - the program asked to end from
 * outside gets its message once, from the program (no element, no agent),
 * and is done when update returns, keeping a code update gave; without
 * one it is simply done; never twice, never from inside update. */
static int terminate_seen, terminate_nested;
static uint32_t terminate_what, terminate_source;
static bool terminate_nested_result;
static void terminate_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    if (m->msg == 61) {
        terminate_seen++;
        terminate_what = m->what;
        terminate_source = m->source;
        terminate_nested_result = kui_app_terminate(app);  /* inside update: no */
        if (terminate_nested++ == 0 && *(const int *)user == 1)
            kui_quit(app, 9);           /* the app's own code stays */
    }
}
static void test_terminate(void)
{
    static int st, quit_with_code = 1;
    struct kui_app_def def = { .size = sizeof def, .title = "Ends", .state = &st,
                               .view = move_view, .update = terminate_update,
                               .user = &quit_with_code };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "terminate: kui_app_create");
    kui_app_frame(app, 200, 100);
    CHECK(kui_version_minor() >= 15, "1.15");
    CHECK(KUI_WHAT_TERMINATE == 36, "KUI_WHAT_TERMINATE is 36");
    CHECK(kui_app_on_terminate(app) == 0 && kui_app_on_terminate(NULL) == 0, "none asked");
    CHECK(kui_on_terminate(app, 0) == -EINVAL && kui_on_terminate(NULL, 61) == -EINVAL,
          "msg 0 or no app: refused");
    CHECK(kui_on_terminate(app, 61) == 0 && kui_app_on_terminate(app) == 61, "asked");
    CHECK(!kui_app_done(app, NULL), "still running");
    int code = -1;
    CHECK(kui_app_terminate(app) && kui_app_done(app, &code), "ended");
    CHECK(terminate_seen == 1 && terminate_what == KUI_WHAT_TERMINATE &&
          terminate_source == KUI_SOURCE_PROGRAM, "its message once, from the program "
          "(seen %d, what %u, source %u)", terminate_seen, terminate_what, terminate_source);
    CHECK(!terminate_nested_result, "not again from inside update");
    CHECK(code == 9, "the code update gave stays (%d)", code);
    CHECK(!kui_app_terminate(app) && terminate_seen == 1, "done already: nothing more");
    CHECK(!kui_app_terminate(NULL), "no app");
    kui_app_destroy(app);

    /* Without kui_on_terminate: done at once with 0, update not asked. */
    terminate_seen = 0;
    quit_with_code = 0;
    CHECK(kui_app_create(&def, &app) == 0, "terminate 2: kui_app_create");
    kui_app_frame(app, 200, 100);
    code = -1;
    CHECK(kui_app_terminate(app) && kui_app_done(app, &code) && code == 0 &&
          terminate_seen == 0, "no message asked: just done (code %d)", code);
    kui_app_destroy(app);
}

static void test_window_asks(void)
{
    static struct asks_state s;
    memset(&s, 0, sizeof s);
    struct kui_app_def def = { .size = sizeof def, .title = "Music", .state = &s,
                               .view = asks_view, .update = asks_update, .summon_msg = 40 };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "asks: kui_app_create");
    kui_app_frame(app, 300, 120);

    /* the title */
    CHECK(strcmp(kui_app_title(app), "Music") == 0, "the title given");
    uint32_t serial = kui__app_title_serial(app);
    CHECK(kui_set_title(app, "Music - Song") == 0 && strcmp(kui_app_title(app), "Music - Song") == 0 &&
          kui__app_title_serial(app) != serial, "a new title");
    char long_title[KUI_TITLE_MAX + 1];
    memset(long_title, 'a', sizeof long_title - 1);
    long_title[KUI_TITLE_MAX] = '\0';
    CHECK(kui_set_title(app, long_title) == -ENAMETOOLONG, "a title too long");
    long_title[KUI_TITLE_MAX - 1] = '\0';
    CHECK(kui_set_title(app, long_title) == 0, "the longest title");
    CHECK(kui_set_title(app, "two\nlines") == -EINVAL && kui_set_title(app, "bad \xC3") == -EINVAL &&
          kui_set_title(app, NULL) == -EINVAL && kui_set_title(NULL, "x") == -EINVAL,
          "bad titles refused");
    CHECK(strcmp(kui_app_title(app), long_title) == 0, "a refused title changes nothing");
    CHECK(kui_set_title(app, "Été") == 0, "UTF-8 is fine");

    /* bring to the front: one ask, taken once */
    CHECK(!kui__app_take_front(app) && kui_bring_to_front(app) == 0 && kui__app_take_front(app) &&
          !kui__app_take_front(app), "to the front, once");

    /* 1.2: frames and full screen are asks, read back headless */
    CHECK(kui_frames(NULL, 5) == -EINVAL && kui_full_screen(NULL, true) == -EINVAL &&
          kui_app_frames(NULL) == 0 && !kui_app_full_screen(NULL), "no app");
    CHECK(kui_app_frames(app) == 0 && kui_frames(app, 77) == 0 && kui_app_frames(app) == 77 &&
          kui_frames(app, 0) == 0 && kui_app_frames(app) == 0, "frames on and off");
    CHECK(!kui_app_full_screen(app) && kui_full_screen(app, true) == 0 &&
          kui_app_full_screen(app) && kui_full_screen(app, false) == 0 &&
          !kui_app_full_screen(app), "full screen asked and taken back");
    CHECK(kui_version_minor() >= 2, "1.2");

    /* watching handles: once each, then again only when asked */
    CHECK(kui_watch(app, -1, 5) == -EINVAL && kui_watch(app, 3, 0) == -EINVAL, "bad watches");
    CHECK(kui_watch(app, 3, 5) == 0 && kui_app_watching(app, 3) == 5, "watch 3");
    CHECK(kui_watch(app, 3, 6) == 0 && kui_app_watching(app, 3) == 6, "its message changed");
    for (int h = 10; h < 10 + KUI_WATCH_MAX - 1; h++)
        CHECK(kui_watch(app, h, 7) == 0, "watch %d", h);
    CHECK(kui_watch(app, 99, 7) == -ENOSPC, "the limit");
    int handles[KUI_WATCH_MAX];
    CHECK(kui__app_watches(app, handles, KUI_WATCH_MAX) == KUI_WATCH_MAX && handles[0] == 3,
          "the runner's list");
    CHECK(kui__app_ready(app, 3, 1) && s.count == 1 && s.msg == 6 && s.what == KUI_WHAT_READY &&
          s.value == 3 && s.last == 1 && s.source == KUI_SOURCE_PROGRAM, "ready: its message");
    CHECK(kui_app_watching(app, 3) == 0 && !kui__app_ready(app, 3, 1) && s.count == 1,
          "once: no second message until watched again");
    CHECK(kui_unwatch(app, 3) == -ENOENT && kui_unwatch(app, 10) == 0 &&
          kui_app_watching(app, 10) == 0, "unwatch");
    for (int h = 11; h < 10 + KUI_WATCH_MAX - 1; h++)
        CHECK(kui_unwatch(app, h) == 0, "unwatch %d", h);
    CHECK(kui__app_watches(app, handles, KUI_WATCH_MAX) == 0, "none left");

    /* the tray */
    CHECK(kui_tray_set(app, KUI_TRAY_MAX, "", "x", 9) == -EINVAL &&
          kui_tray_set(app, 0, "", "x", 0) == -EINVAL, "bad tray icons");
    char tip[KUI_TRAY_TIP_MAX + 1];
    memset(tip, 't', KUI_TRAY_TIP_MAX);
    tip[KUI_TRAY_TIP_MAX] = '\0';
    CHECK(kui_tray_set(app, 0, NULL, tip, 9) == -ENAMETOOLONG && kui_app_tray(app, 0) == 0,
          "a tooltip too long, nothing set");
    struct kui_tray_item one = { .size = sizeof one, .label = "Show" };
    CHECK(kui_tray_menu(app, 0, &one, 1) == -ENOENT, "a menu before its icon");
    CHECK(kui_tray_set(app, 0, NULL, "Playing", 9) == 0 && kui_app_tray(app, 0) == 9, "icon 0");
    const struct kui__tray *t = kui__app_tray_of(app, 0);
    uint32_t tray_serial = t->serial;
    struct kui_tray_item items[3] = {
        { .size = sizeof items[0], .label = "Now playing", .flags = KUI_TRAY_ITEM_DISABLED },
        { .size = sizeof items[0], .flags = KUI_TRAY_ITEM_SEPARATOR },
        { .size = sizeof items[0], .label = "Quit", .flags = KUI_TRAY_ITEM_BOLD },
    };
    CHECK(kui_tray_menu(app, 0, items, 3) == 0 && t->item_count == 3 &&
          strcmp(t->items[2].label, "Quit") == 0 && t->items[1].label[0] == '\0' &&
          t->serial != tray_serial, "its menu");
    struct kui_tray_item bad = { .size = sizeof bad, .label = "x", .flags = 1u << 7 };
    CHECK(kui_tray_menu(app, 0, &bad, 1) == -EINVAL && t->item_count == 3, "an unknown flag");
    bad = (struct kui_tray_item){ .size = 4, .label = "x" };
    CHECK(kui_tray_menu(app, 0, &bad, 1) == -EINVAL, "an item too short");
    CHECK(kui_tray_menu(app, 0, items, KUI_TRAY_ITEMS_MAX + 1) == -EINVAL, "too many items");
    CHECK(kui__app_tray_event(app, 0, KUI_WHAT_TRAY, 2) && s.msg == 9 && s.what == KUI_WHAT_TRAY &&
          s.value == 0 && s.x == 2 && s.source == KUI_SOURCE_PERSON, "a right click");
    CHECK(kui__app_tray_event(app, 0, KUI_WHAT_TRAY_MENU, 2) && s.what == KUI_WHAT_TRAY_MENU &&
          s.last == 2, "Quit chosen");
    uint32_t before = s.count;
    CHECK(!kui__app_tray_event(app, 0, KUI_WHAT_TRAY_MENU, 3) &&
          !kui__app_tray_event(app, 1, KUI_WHAT_TRAY, 1) &&
          !kui__app_tray_event(app, 0, KUI_WHAT_PRESS, 1) && s.count == before,
          "an item or icon we never set: nothing");
    CHECK(kui_tray_remove(app, 1) == -ENOENT && kui_tray_remove(app, 0) == 0 &&
          kui_app_tray(app, 0) == 0 && t->serial != tray_serial && t->item_count == 0,
          "removed");
    CHECK(kui_tray_set(app, 0, "music", NULL, 9) == 0 && t->item_count == 0 &&
          strcmp(t->icon, "music") == 0 && t->tip[0] == '\0', "set again: no old menu");

    /* summoned */
    CHECK(kui__app_summon(app) && s.msg == 40 && s.what == KUI_WHAT_SUMMON &&
          s.source == KUI_SOURCE_PERSON, "summoned");
    kui_app_destroy(app);
    def.summon_msg = 0;
    CHECK(kui_app_create(&def, &app) == 0 && !kui__app_summon(app), "no summon_msg: the runner's");
    kui_app_destroy(app);

    /* the pointer's shape an element asks for; an unknown one is the toolkit's */
    kui_ui *ui = new_ui();
    kui_begin(ui, 300, 200);
    kui_column(ui, KUI_KEY("col")) {
        kui_button(ui, "Painted field", KUI_KEY("b"), .msg = 1, .cursor = KUI_CURSOR_TEXT);
        kui_button(ui, "Odd", KUI_KEY("odd"), .msg = 2, .cursor = 200);
        kui_button(ui, "Film", KUI_KEY("film"), .msg = 3, .cursor = KUI_CURSOR_NONE);
    }
    CHECK(kui_end(ui) == 0, "cursor frame");
    struct gfx_rect b = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("col")), kui_key("b")));
    pointer(ui, KUI_EV_POINTER_MOVE, b.x + 4, b.y + 4);
    CHECK(kui_cursor(ui) == KUI_CURSOR_TEXT, "the element's own shape: %d", (int)kui_cursor(ui));
    struct gfx_rect o = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("col")), kui_key("odd")));
    pointer(ui, KUI_EV_POINTER_MOVE, o.x + 4, o.y + 4);
    CHECK(kui_cursor(ui) == KUI_CURSOR_ARROW, "an unknown shape: the arrow");
    /* 1.2's hidden pointer is a known shape (it was taken for an unknown
     * one until December 2026: a playing film's pointer never hid) */
    struct gfx_rect fl = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("col")), kui_key("film")));
    pointer(ui, KUI_EV_POINTER_MOVE, fl.x + 4, fl.y + 4);
    CHECK(kui_cursor(ui) == KUI_CURSOR_NONE, "no pointer over the film: %d", (int)kui_cursor(ui));
    kui_destroy(ui);
}

/* TK7: a custom element that says which parts changed is redrawn only
 * there; with anything else changed, too many parts, or none given, all
 * of it. The painter sees each part as the surface's clip. */
struct parts_painter {
    struct gfx_rect clips[8];
    int calls;
};

static void parts_paint(void *user, struct gfx_surface *s, struct gfx_rect r,
                        const struct kui_theme *theme, uint32_t scale)
{
    (void)r; (void)theme; (void)scale;
    struct parts_painter *pp = user;
    if (pp->calls < 8)
        pp->clips[pp->calls] = s->clip;
    pp->calls++;
}

static void parts_frame(kui_ui *ui, struct kui_painter *pa, int32_t h,
                        const struct gfx_rect *changed, uint32_t count)
{
    kui_begin(ui, 200, 200);
    kui_column(ui, KUI_KEY("col"), .pad = KUI_EDGES(10)) {
        kui_custom(ui, KUI_KEY("grid"), .width = KUI_FIXED(100), .height = KUI_FIXED(h),
                   .painter = pa, .changed = changed, .changed_count = count);
    }
    CHECK(kui_end(ui) == 0, "parts frame");
}

static void test_changed_parts(void)
{
    static uint32_t pixels[200 * 200];
    struct gfx_surface s;
    gfx_surface_init(&s, pixels, 200, 200, 200);
    struct parts_painter pp = { .calls = 0 };
    struct kui_painter pa = { .paint = parts_paint, .user = &pp, .version = 1 };
    kui_ui *ui = new_ui();
    parts_frame(ui, &pa, 100, NULL, 0);
    kui_paint(ui, &s, true);
    CHECK(pp.calls >= 1, "drawn at first");
    /* one row changed: only it is damaged, and the painter sees it */
    static const struct gfx_rect row = { 0, 20, 100, 10 };
    pa.version = 2;
    parts_frame(ui, &pa, 100, &row, 1);
    const struct gfx_damage *d = kui_damage(ui);
    CHECK(d->count == 1 && d->rects[0].x == 10 && d->rects[0].y == 30 && d->rects[0].w == 100 &&
          d->rects[0].h == 10, "only the row: %u rects, first %d,%d %dx%d", d->count,
          d->count > 0 ? d->rects[0].x : -1, d->count > 0 ? d->rects[0].y : -1,
          d->count > 0 ? d->rects[0].w : -1, d->count > 0 ? d->rects[0].h : -1);
    pp.calls = 0;
    kui_paint(ui, &s, false);
    CHECK(pp.calls == 1 && pp.clips[0].y == 30 && pp.clips[0].h == 10, "painted the row only");
    /* a part reaching outside is cut to the element */
    static const struct gfx_rect wide = { -50, 95, 400, 40 };
    pa.version = 3;
    parts_frame(ui, &pa, 100, &wide, 1);
    d = kui_damage(ui);
    CHECK(d->count == 1 && d->rects[0].x == 10 && d->rects[0].y == 105 && d->rects[0].w == 100 &&
          d->rects[0].h == 5, "cut to the element");
    kui_paint(ui, &s, false);
    /* the same version: nothing at all, whatever parts are named */
    parts_frame(ui, &pa, 100, &row, 1);
    CHECK(kui_damage(ui)->count == 0, "nothing changed");
    /* the size changed too: all of it (and where it was) */
    pa.version = 4;
    parts_frame(ui, &pa, 120, &row, 1);
    d = kui_damage(ui);
    struct gfx_rect all = d->count > 0 ? d->rects[0] : (struct gfx_rect){ 0 };
    for (uint32_t i = 1; i < d->count; i++)
        all = gfx_rect_union(all, d->rects[i]);
    CHECK(all.y <= 10 && all.h >= 120, "a new size: all of it (%d,%d %dx%d)", all.x, all.y,
          all.w, all.h);
    kui_paint(ui, &s, false);
    /* no parts named: all of it */
    pa.version = 5;
    parts_frame(ui, &pa, 120, NULL, 0);
    d = kui_damage(ui);
    CHECK(d->count >= 1 && d->rects[0].h >= 120, "no parts: all of it");
    kui_paint(ui, &s, false);
    /* more than a frame keeps: all of it */
    static struct gfx_rect many[KUI_CHANGED_MAX + 1];
    for (uint32_t i = 0; i <= KUI_CHANGED_MAX; i++)
        many[i] = (struct gfx_rect){ 0, 0, 1, 1 };
    pa.version = 6;
    parts_frame(ui, &pa, 120, many, KUI_CHANGED_MAX + 1);
    d = kui_damage(ui);
    CHECK(d->count >= 1 && d->rects[0].h >= 120, "too many parts: all of it");
    kui_destroy(ui);
}

/* TK7: raw keys. A focused KUI_RAW_KEYS custom element gets the platform's
 * key events untouched (Tab included) as KUI_WHAT_RAW_KEY; with a dialog
 * open, the focus elsewhere, no msg or disabled, kui translates as before. */
struct raw_state {
    int raws, presses;
    uint32_t last_size;
    char last[8];
    bool dialog, disabled, no_msg;
};
enum { RAW_GRID = 1, RAW_BUTTON, RAW_DIALOG };

static void raw_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct raw_state *st = state;
    static const struct kui_painter pa = { 0 };
    kui_column(ui, KUI_KEY("col")) {
        kui_custom(ui, KUI_KEY("grid"), .width = KUI_FIXED(100), .height = KUI_FIXED(50),
                   .painter = &pa, .msg = st->no_msg ? 0 : RAW_GRID,
                   .flags = KUI_FOCUSABLE | KUI_RAW_KEYS | (st->disabled ? KUI_DISABLED : 0));
        kui_button(ui, "Next", KUI_KEY("next"), .msg = RAW_BUTTON);
    }
    if (st->dialog) {
        kui_dialog_open(ui, KUI_P(KUI_KEY("dlg"), .msg = RAW_DIALOG), "Sure?");
        kui_button(ui, "OK", KUI_KEY("ok"), .msg = RAW_DIALOG);
        kui_close(ui);
    }
}

static void raw_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app; (void)user;
    struct raw_state *st = state;
    if (m->msg == RAW_GRID && m->what == KUI_WHAT_RAW_KEY) {
        st->raws++;
        st->last_size = m->raw_size;
        memcpy(st->last, m->raw, m->raw_size < sizeof st->last ? m->raw_size : sizeof st->last);
        /* the test's commands, as keys */
        const char *k = m->raw;
        if (k[0] == 'D')
            st->dialog = true;
        else if (k[0] == 'X')
            st->disabled = true;
        else if (k[0] == 'N')
            st->no_msg = true;
    } else if (m->msg == RAW_DIALOG) {
        st->dialog = false;
    } else if (m->msg == RAW_BUTTON) {
        st->presses++;
        st->disabled = false;
    }
}

static void test_raw_keys(void)
{
    static struct raw_state st;
    struct kui_app_def def = { .size = sizeof def, .state = &st, .state_size = sizeof st,
                               .view = raw_view, .update = raw_update };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "raw: create");
    if (app == NULL)
        return;
    kui_app_frame(app, 300, 200);
    kui_ui *ui = kui_app_ui(app);
    kui_id col = kui_child_id(root_id(), kui_key("col"));
    kui_id grid = kui_child_id(col, kui_key("grid"));
    kui_id next = kui_child_id(col, kui_key("next"));
    /* not focused yet: kui's */
    CHECK(!kui_app_raw_key(app, "abc", 3), "raw: no focus, not taken");
    CHECK(kui_act(ui, grid, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "raw: focus the grid");
    kui_app_frame(app, 300, 200);
    CHECK(kui_app_raw_key(app, "tab\t", 4) && st.raws == 1 && st.last_size == 4 &&
          memcmp(st.last, "tab\t", 4) == 0, "raw: the bytes reach update");
    CHECK(!kui_app_raw_key(app, NULL, 4) && !kui_app_raw_key(app, "x", 0), "raw: nothing");
    /* a Tab through kui is not taken raw, and still moves the focus */
    struct kui_event tab = { .size = sizeof tab, .kind = KUI_EV_KEY_DOWN, .key = KUI_KEY_TAB };
    kui_app_event(app, &tab);
    kui_app_frame(app, 300, 200);
    CHECK(!kui_app_raw_key(app, "a", 1) && st.raws == 1, "raw: the focus moved on");
    CHECK(kui_act(ui, grid, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "raw: back to the grid");
    kui_app_frame(app, 300, 200);
    /* a dialog has the keys */
    CHECK(kui_app_raw_key(app, "D", 1) && st.raws == 2, "raw: opens the dialog");
    kui_app_frame(app, 300, 200);
    CHECK(st.dialog && !kui_app_raw_key(app, "a", 1) && st.raws == 2, "raw: a dialog's");
    kui_id ok = kui_child_id(kui_child_id(root_id(), kui_key("dlg")), kui_key("ok"));
    CHECK(kui_act(ui, ok, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0, "raw: OK");
    kui_app_event(app, &(struct kui_event){ .size = sizeof(struct kui_event) });  /* take it */
    kui_app_frame(app, 300, 200);
    CHECK(!st.dialog, "raw: the dialog closed");
    CHECK(kui_act(ui, grid, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "raw: focus again");
    kui_app_frame(app, 300, 200);
    CHECK(kui_app_raw_key(app, "b", 1) && st.raws == 3, "raw: after the dialog");
    /* disabled, or without a message: not raw */
    CHECK(kui_app_raw_key(app, "X", 1) && st.raws == 4, "raw: disable it");
    kui_app_frame(app, 300, 200);
    CHECK(st.disabled && !kui_app_raw_key(app, "c", 1) && st.raws == 4, "raw: disabled");
    CHECK(kui_act(ui, next, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0, "raw: enable it");
    kui_app_event(app, &(struct kui_event){ .size = sizeof(struct kui_event) });
    kui_app_frame(app, 300, 200);
    CHECK(kui_act(ui, grid, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "raw: focus once more");
    kui_app_frame(app, 300, 200);
    CHECK(kui_app_raw_key(app, "N", 1) && st.raws == 5, "raw: take its msg");
    kui_app_frame(app, 300, 200);
    CHECK(st.no_msg && !kui_app_raw_key(app, "c", 1) && st.raws == 5, "raw: no msg");
    kui_app_destroy(app);
}

/* TK7: the middle button on a tab sends KUI_WHAT_MIDDLE with its value;
 * not on a disabled one; a tracked element's press carries the
 * modifiers held. */
static void test_middle_and_modifiers(void)
{
    kui_ui *ui = new_ui();
    static const struct kui_painter pa = { 0 };
    kui_begin(ui, 400, 200);
    kui_row(ui, KUI_KEY("r"), .gap = 4) {
        kui_tab(ui, "One", KUI_KEY("t1"), .variant = KUI_TAB_PAGE, .msg = 5, .value = 3);
        kui_tab(ui, "Off", KUI_KEY("t2"), .variant = KUI_TAB_PAGE, .msg = 5, .value = 4,
                .flags = KUI_DISABLED);
        kui_custom(ui, KUI_KEY("c"), .width = KUI_FIXED(60), .height = KUI_FIXED(30),
                   .painter = &pa, .msg = 6, .flags = KUI_TRACK);
    }
    CHECK(kui_end(ui) == 0, "middle frame");
    kui_id row = kui_child_id(root_id(), kui_key("r"));
    struct gfx_rect t1 = rect_of(ui, kui_child_id(row, kui_key("t1")));
    struct gfx_rect t2 = rect_of(ui, kui_child_id(row, kui_key("t2")));
    struct gfx_rect c = rect_of(ui, kui_child_id(row, kui_key("c")));
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 2,
                           .x = t1.x + 5, .y = t1.y + 5 };
    kui_event(ui, &e);
    struct kui_msg m;
    CHECK(kui_message(ui, &m) && m.msg == 5 && m.what == KUI_WHAT_MIDDLE && m.value == 3,
          "middle on a tab");
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    while (kui_message(ui, &m))
        ;
    e.kind = KUI_EV_POINTER_DOWN;
    e.x = t2.x + 5;
    e.y = t2.y + 5;
    kui_event(ui, &e);
    CHECK(!kui_message(ui, &m), "not on a disabled tab");
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    e = (struct kui_event){ .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 1,
                            .x = c.x + 5, .y = c.y + 5, .modifiers = KUI_MOD_SHIFT };
    kui_event(ui, &e);
    CHECK(kui_message(ui, &m) && m.msg == 6 && m.what == KUI_WHAT_DOWN &&
          m.modifiers == KUI_MOD_SHIFT, "Shift with a tracked press");
    kui_destroy(ui);
}

/* 1.3: KUI_ALL_BUTTONS. A tracked element that asked follows the right
 * and middle buttons as the left (press, drag, release, .button saying
 * which, the press's modifiers); the first button owns the drag; a right
 * press and release that didn't move still asks for the menu (after the
 * UP); one that dragged doesn't. Without the flag nothing changes: the
 * right button asks for the menu at the press, the middle sends
 * KUI_WHAT_MIDDLE, and neither drags; the left gives .button 1 both ways. */
static void all_buttons_frame(kui_ui *ui, uint32_t flags)
{
    static const struct kui_painter pa = { 0 };
    kui_begin(ui, 400, 200);
    kui_row(ui, KUI_KEY("r")) {
        kui_custom(ui, KUI_KEY("c"), .width = KUI_FIXED(200), .height = KUI_FIXED(100),
                   .painter = &pa, .msg = 9, .flags = flags);
    }
    CHECK(kui_end(ui) == 0, "all buttons frame");
}

static void press_btn(kui_ui *ui, uint32_t kind, int32_t x, int32_t y, uint32_t button,
                    uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = button,
                           .modifiers = mods };
    kui_event(ui, &e);
}

static int drain_count(kui_ui *ui)
{
    struct kui_msg m;
    int n = 0;
    while (kui_message(ui, &m))
        n++;
    return n;
}

static void test_all_buttons(void)
{
    kui_ui *ui = new_ui();
    all_buttons_frame(ui, KUI_TRACK | KUI_ALL_BUTTONS);
    struct gfx_rect c = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("r")),
                                                 kui_key("c")));
    int32_t x = c.x + 20, y = c.y + 20;
    struct kui_msg m;
    for (uint32_t b = 1; b <= 3; b++) {
        press_btn(ui, KUI_EV_POINTER_DOWN, x, y, b, KUI_MOD_CTRL);
        CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_DOWN && m.button == b &&
              m.modifiers == KUI_MOD_CTRL && m.x == 20 && m.y == 20 && m.last == 1,
              "a press says its button");
        press_btn(ui, KUI_EV_POINTER_MOVE, x + 30, y + 10, 0, 0);
        CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_DRAG && m.button == b &&
              m.x == 50 && m.y == 30 && m.modifiers == KUI_MOD_CTRL, "a drag says it too");
        /* another button pressed and let go meanwhile: nothing */
        uint32_t other = b == 1 ? 3 : 1;
        press_btn(ui, KUI_EV_POINTER_DOWN, x + 30, y + 10, other, 0);
        press_btn(ui, KUI_EV_POINTER_UP, x + 30, y + 10, other, 0);
        CHECK(!kui_message(ui, &m), "the first button owns the drag");
        press_btn(ui, KUI_EV_POINTER_UP, x + 30, y + 10, b, 0);
        CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_UP && m.button == b && m.value == 1,
              "the release says its button");
        CHECK(!kui_message(ui, &m), "a right drag asks for no menu");
        press_btn(ui, KUI_EV_POINTER_MOVE, x, y, 0, 0);
        CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_HOVER && m.button == 0,
              "a hover holds no button");
    }
    /* a right-click that didn't move: DOWN, UP, then the menu, in the window */
    press_btn(ui, KUI_EV_POINTER_DOWN, x, y, 3, 0);
    press_btn(ui, KUI_EV_POINTER_UP, x + 2, y + 1, 3, 0);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_DOWN && m.button == 3, "right down");
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_UP && m.button == 3, "right up");
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_MENU && m.msg == 9 && m.button == 0 &&
          m.x == x + 2 && m.y == y + 1, "then the menu, where it was let go");
    CHECK(!kui_message(ui, &m), "nothing more");
    /* the window lost the keys during a middle drag: the drag ends */
    press_btn(ui, KUI_EV_POINTER_DOWN, x, y, 2, 0);
    struct kui_event lost = { .size = sizeof lost, .kind = KUI_EV_FOCUS_LOST };
    kui_event(ui, &lost);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_DOWN && m.button == 2, "middle down");
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_UP && m.button == 2 && m.value == 0,
          "ended when the window lost the keys");
    press_btn(ui, KUI_EV_POINTER_UP, x, y, 2, 0);
    CHECK(!kui_message(ui, &m), "its late release sends nothing");
    drain_count(ui);

    /* without the flag: today's behaviour */
    all_buttons_frame(ui, KUI_TRACK);
    press_btn(ui, KUI_EV_POINTER_DOWN, x, y, 3, 0);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_MENU && m.x == x, "1.1: menu at the press");
    press_btn(ui, KUI_EV_POINTER_MOVE, x + 30, y, 0, 0);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_HOVER, "1.1: no right drag");
    press_btn(ui, KUI_EV_POINTER_UP, x + 30, y, 3, 0);
    CHECK(!kui_message(ui, &m), "1.1: no right release");
    press_btn(ui, KUI_EV_POINTER_DOWN, x, y, 2, 0);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_MIDDLE && m.button == 0, "1.1: middle");
    press_btn(ui, KUI_EV_POINTER_UP, x, y, 2, 0);
    drain_count(ui);
    press_btn(ui, KUI_EV_POINTER_DOWN, x, y, 1, 0);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_DOWN && m.button == 1, "left: button 1");
    press_btn(ui, KUI_EV_POINTER_UP, x, y, 1, 0);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_UP && m.button == 1 && m.value == 1,
          "left release");
    drain_count(ui);

    /* the flag means nothing without KUI_TRACK */
    all_buttons_frame(ui, KUI_ALL_BUTTONS);
    press_btn(ui, KUI_EV_POINTER_DOWN, x, y, 2, 0);
    CHECK(!kui_message(ui, &m) || m.what != KUI_WHAT_DOWN, "not tracked: no press");
    press_btn(ui, KUI_EV_POINTER_UP, x, y, 2, 0);
    CHECK(kui_version_minor() >= 3, "1.3");
    kui_destroy(ui);
}

/* 1.4: the scroll bar for a custom element that scrolls itself. At rest it
 * is pixel for pixel the bar of a kui scroll container with the same
 * numbers; its geometry, its parts, the pointer (hover, a page, a drag,
 * the right button ignored), the four looks, and hostile numbers - none
 * of which draws outside the bar or breaks the arithmetic. */
static struct kui_scrollbar sb_make(int32_t x, int32_t y, int32_t w, int32_t h, int64_t total,
                                    int64_t visible, int64_t position)
{
    struct kui_scrollbar sb = { .size = sizeof sb, .rect = gfx_rect_make(x, y, w, h),
                                .total = total, .visible = visible, .position = position };
    return sb;
}

static uint32_t sb_did(struct kui_scrollbar *sb, uint32_t what, int32_t x, int32_t y,
                       uint32_t button)
{
    struct kui_msg m = { .size = sizeof m, .what = what, .x = x, .y = y, .button = button,
                         .value = 1 };
    return kui_scrollbar_pointer(sb, &m, x, y, 100);
}

/* A status badge is round at any size and its sign grows with it (owner,
 * 23 December 2026; K577). Before, the radius was 10 points whatever the
 * size and the sign the subtitle's 16: a 40-point badge was a rounded
 * square with a small sign. */
static uint32_t badge_ink(const struct kui_theme *dark, int32_t side, int32_t wide,
                          bool *corner_empty, bool *middle_filled)
{
    kui_ui *ui = new_ui();
    kui_set_theme(ui, dark);
    struct canvas c;
    canvas_init(&c, 100, 60);
    kui_begin(ui, 100, 60);
    kui_badge(ui, "", KUI_KEY("b"), .variant = KUI_BADGE_INFO, .width = KUI_FIXED(wide),
              .height = KUI_FIXED(side));
    kui_end(ui);
    kui_paint(ui, &c.s, true);
    struct gfx_rect r = rect_of(ui, kui_child_id(root_id(), kui_key("b")));
    uint32_t window = dark->color[KUI_C_WINDOW] & 0xFFFFFFu;
    uint32_t accent = dark->color[KUI_C_ACCENT] & 0xFFFFFFu;
    int32_t in = r.h / 8;               /* outside a circle, inside a 10-point corner */
    *corner_empty = (c.pixels[(r.y + in) * 100 + r.x + in] & 0xFFFFFFu) == window &&
                    (c.pixels[(r.y + r.h - 1 - in) * 100 + r.x + r.w - 1 - in] & 0xFFFFFFu) == window;
    *middle_filled = (c.pixels[(r.y + r.h / 2) * 100 + r.x + 2] & 0xFFFFFFu) == accent;
    int32_t top = -1, bottom = -1;      /* the sign's height: rows with white in */
    for (int32_t y = r.y; y < r.y + r.h; y++)
        for (int32_t x = r.x; x < r.x + r.w; x++) {
            uint32_t p = c.pixels[y * 100 + x];
            if (((p >> 16) & 0xFF) > 0xC0 && ((p >> 8) & 0xFF) > 0xC0 && (p & 0xFF) > 0xC0) {
                if (top < 0)
                    top = y;
                bottom = y;
            }
        }
    uint32_t ink = top < 0 ? 0 : (uint32_t)(bottom - top + 1);
    free(c.pixels);
    kui_destroy(ui);
    return ink;
}

static void test_badge_round(const struct kui_theme *dark)
{
    bool corner, middle;
    uint32_t small = badge_ink(dark, 20, 20, &corner, &middle);
    CHECK(corner && middle && small > 0, "a 20-point badge is round with a sign");
    uint32_t big = badge_ink(dark, 40, 40, &corner, &middle);
    CHECK(corner, "a 40-point badge is round, not a rounded square");
    CHECK(middle, "a 40-point badge is filled to its sides");
    CHECK(big * 10 >= small * 12, "the sign grows with the badge: %u pixels tall at 40, %u at 20",
          (unsigned)big, (unsigned)small);
    badge_ink(dark, 30, 60, &corner, &middle);
    CHECK(corner && middle, "a wide badge is a pill");
}

static void test_scrollbar(const struct kui_theme *dark)
{
    /* at rest: the scroll container's bar, at three positions and two scales */
    for (uint32_t scale = 100; scale <= 150; scale += 50)
        for (int wheel = 0; wheel < 3; wheel++) {
            kui_ui *ui = new_ui();
            kui_set_theme(ui, dark);
            kui_set_scale(ui, scale);
            struct canvas a, b;
            canvas_init(&a, 200, 160);
            canvas_init(&b, 200, 160);
            for (int pass = 0; pass < 2; pass++) {
                kui_begin(ui, 200, 160);
                kui_scroll(ui, KUI_KEY("s"), .width = KUI_FIXED(120), .height = KUI_FIXED(90))
                    for (int i = 0; i < 12; i++)
                        kui_box(ui, .key = kui_key_n("b", (uint64_t)i), .width = KUI_FIXED(40),
                                .height = KUI_FIXED(25));
                kui_end(ui);
                if (pass == 0 && wheel > 0) {
                    struct gfx_rect sr = rect_of(ui, kui_child_id(root_id(), kui_key("s")));
                    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_WHEEL,
                                           .x = sr.x + 10, .y = sr.y + 10,
                                           .delta = wheel == 1 ? 2 : 100 };
                    kui_event(ui, &e);
                }
            }
            kui_paint(ui, &a.s, true);
            kui_id sid = kui_child_id(root_id(), kui_key("s"));
            struct gfx_rect sr = rect_of(ui, sid);
            struct gfx_rect first = rect_of(ui, kui_child_id(sid, kui_key_n("b", 0)));
            int32_t content = kui_px(ui, 25) * 12;
            gfx_fill_rect(&b.s, gfx_surface_rect(&b.s), dark->color[KUI_C_WINDOW]);
            struct kui_scrollbar sb = sb_make(sr.x + sr.w - kui_px(ui, KUI_SCROLLBAR_ROOM), sr.y,
                                              kui_px(ui, KUI_SCROLLBAR_ROOM), sr.h, content,
                                              sr.h, sr.y - first.y);
            CHECK(wheel == 0 ? sb.position == 0 : sb.position > 0, "the box scrolled (%d)",
                  (int)sb.position);
            kui_scrollbar_paint(&b.s, &sb, 0, 0, dark, scale);
            CHECK(memcmp(a.pixels, b.pixels, 200u * 160u * 4u) == 0,
                  "at rest it is the scroll box's bar (scale %u, wheel %d)", scale, wheel);
            free(a.pixels);
            free(b.pixels);
            kui_destroy(ui);
        }

    /* geometry: 300 units, 100 in sight, a 12 x 200 bar */
    struct kui_scrollbar sb = sb_make(10, 20, 12, 200, 300, 100, 0);
    struct gfx_rect t = kui_scrollbar_thumb(&sb, 100);
    CHECK(rect_is(t, 10, 22, 12, 65), "the thumb at the top: " RECT_FMT, RECT_ARGS(t));
    sb.position = 200;
    t = kui_scrollbar_thumb(&sb, 100);
    CHECK(rect_is(t, 10, 153, 12, 65), "at the end: " RECT_FMT, RECT_ARGS(t));
    sb.position = 5000;
    CHECK(rect_is(kui_scrollbar_thumb(&sb, 100), 10, 153, 12, 65), "past the end: at the end");
    CHECK(kui_scrollbar_hit(&sb, 15, 30, 100) == KUI_SCROLLBAR_BACK &&
          kui_scrollbar_hit(&sb, 15, 160, 100) == KUI_SCROLLBAR_THUMB &&
          kui_scrollbar_hit(&sb, 9, 160, 100) == KUI_SCROLLBAR_NONE, "its parts");
    CHECK(kui_scrollbar_position_at(&sb, 22, 100) == 0 &&
          kui_scrollbar_position_at(&sb, 153, 100) == 200 &&
          kui_scrollbar_position_at(&sb, -9999, 100) == 0 &&
          kui_scrollbar_position_at(&sb, 9999, 100) == 200 &&
          kui_scrollbar_position_at(&sb, 22 + 131 / 2, 100) == 99, "positions along it");
    struct kui_scrollbar across = sb_make(0, 50, 200, 12, 1000, 500, 250);
    across.across = true;
    t = kui_scrollbar_thumb(&across, 100);
    CHECK(rect_is(t, 2 + 49, 50, 98, 12), "across: " RECT_FMT, RECT_ARGS(t));
    struct kui_scrollbar all = sb_make(0, 0, 12, 100, 50, 80, 3);
    CHECK(gfx_rect_empty(kui_scrollbar_thumb(&all, 100)) &&
          kui_scrollbar_hit(&all, 5, 5, 100) == KUI_SCROLLBAR_NONE &&
          sb_did(&all, KUI_WHAT_DOWN, 5, 5, 1) == 0, "all in sight: no thumb, nothing taken");

    /* the pointer: near, a page forward, a drag, the right button */
    sb = sb_make(0, 0, 12, 200, 300, 100, 0);
    CHECK(sb_did(&sb, KUI_WHAT_HOVER, 5, 150, 0) == KUI_SCROLLBAR_REDRAW &&
          sb.hot == KUI_SCROLLBAR_FORWARD, "the pointer comes near");
    CHECK(sb_did(&sb, KUI_WHAT_HOVER, 5, 151, 0) == 0, "moving on the track: nothing new");
    CHECK(sb_did(&sb, KUI_WHAT_DOWN, 5, 150, 3) == 0 && sb.position == 0, "the right button: no");
    uint32_t did = sb_did(&sb, KUI_WHAT_DOWN, 5, 150, 1);
    CHECK(did == (KUI_SCROLLBAR_USED | KUI_SCROLLBAR_MOVED | KUI_SCROLLBAR_REDRAW) &&
          sb.position == 100, "a click on the track: a page (%u, %d)", did, (int)sb.position);
    sb_did(&sb, KUI_WHAT_UP, 5, 150, 1);
    sb.page = 7;
    sb_did(&sb, KUI_WHAT_DOWN, 5, 3, 1);
    CHECK(sb.position == 93, "a page of the program's own: %d", (int)sb.position);
    sb_did(&sb, KUI_WHAT_UP, 5, 3, 1);
    sb.position = 0;
    did = sb_did(&sb, KUI_WHAT_DOWN, 5, 30, 1);
    CHECK(sb.dragging && sb.grab == 28 && (did & KUI_SCROLLBAR_USED) &&
          !(did & KUI_SCROLLBAR_MOVED), "the thumb taken");
    did = sb_did(&sb, KUI_WHAT_DRAG, 900, 30 + 131 / 2, 1);
    CHECK((did & KUI_SCROLLBAR_MOVED) && sb.position == 99, "dragged half way: %d",
          (int)sb.position);
    sb_did(&sb, KUI_WHAT_DRAG, 5, 100000, 1);
    CHECK(sb.position == 200, "dragged far past the end: at the end");
    CHECK(sb_did(&sb, KUI_WHAT_LEAVE, 0, 0, 0) == 0 && sb.dragging, "a drag outlives leaving");
    did = sb_did(&sb, KUI_WHAT_UP, 50, 50, 1);
    CHECK((did & KUI_SCROLLBAR_USED) && !sb.dragging && sb.hot == KUI_SCROLLBAR_NONE,
          "let go away from it");
    CHECK(sb_did(&sb, KUI_WHAT_DRAG, 5, 5, 1) == 0, "a drag not begun on it isn't its");
    CHECK(sb_did(&sb, KUI_WHAT_WHEEL, 5, 5, 0) == 0, "the wheel stays the program's");

    /* the four looks differ, and none draws outside the bar */
    uint64_t looks[4];
    for (int k = 0; k < 4; k++) {
        struct canvas c;
        canvas_init(&c, 60, 240);
        gfx_fill_rect(&c.s, gfx_surface_rect(&c.s), 0xFF123456u);
        sb = sb_make(20, 10, 12, 200, 300, 100, 100);
        sb.hot = k == 0 ? KUI_SCROLLBAR_NONE : k == 1 ? KUI_SCROLLBAR_BACK : KUI_SCROLLBAR_THUMB;
        sb.dragging = k == 3;
        kui_scrollbar_paint(&c.s, &sb, 5, 7, dark, 100);
        looks[k] = canvas_hash(&c);
        bool outside_kept = true;
        for (int32_t y = 0; y < 240; y++)
            for (int32_t x = 0; x < 60; x++)
                if (!gfx_rect_contains(gfx_rect_make(25, 17, 12, 200), x, y) &&
                    c.pixels[y * 60 + x] != 0xFF123456u)
                    outside_kept = false;
        CHECK(outside_kept, "look %d: nothing outside the bar", k);
        /* the thumb's middle has the look's colour over the ground */
        uint32_t want = k == 3 ? KUI_C_SCROLL_THUMB_DRAG : k == 2 ? KUI_C_SCROLL_THUMB_NEAR
                                                                   : KUI_C_SCROLL_THUMB;
        CHECK(c.pixels[(17 + 2 + 65 + 30) * 60 + 25 + 12 - 2 - 2] != 0xFF123456u &&
              dark->color[want] != 0, "look %d: the pill is drawn", k);
        free(c.pixels);
    }
    CHECK(looks[0] != looks[1] && looks[1] != looks[2] && looks[2] != looks[3],
          "rest, near, on the thumb and dragging look different");

    /* hostile numbers: clamped, never outside, never a trap (UBSan) */
    static const int64_t wild[] = { INT64_MIN, -1, 0, 1, 7, INT32_MAX, (int64_t)INT32_MAX + 1,
                                    INT64_MAX / 3, INT64_MAX };
    struct canvas c;
    canvas_init(&c, 40, 40);
    for (size_t i = 0; i < sizeof wild / sizeof wild[0]; i++)
        for (size_t j = 0; j < sizeof wild / sizeof wild[0]; j++)
            for (size_t k = 0; k < sizeof wild / sizeof wild[0]; k += 2) {
                sb = sb_make(4, 4, 12, 30, wild[i], wild[j], wild[k]);
                sb.page = wild[(i + k) % 9];
                t = kui_scrollbar_thumb(&sb, 100);
                CHECK(gfx_rect_empty(t) || (t.y >= 6 && t.y + t.h <= 32 && t.h >= 24),
                      "wild %zu %zu %zu: the thumb stays on the track", i, j, k);
                int64_t range = wild[i] > 0 ? wild[i] - (wild[j] < 0 ? 0 : wild[j] > wild[i]
                                                         ? wild[i] : wild[j]) : 0;
                int64_t p = kui_scrollbar_position_at(&sb, 20, 100);
                CHECK(p >= 0 && p <= range, "wild: a position in range");
                uint32_t moved = sb_did(&sb, KUI_WHAT_DOWN, 8, 31, 1) |
                                 sb_did(&sb, KUI_WHAT_DRAG, 8, INT32_MAX, 1);
                CHECK(!(moved & KUI_SCROLLBAR_MOVED) || (sb.position >= 0 && sb.position <= range),
                      "wild: moved within range");
                sb_did(&sb, KUI_WHAT_UP, 8, 31, 1);
                gfx_fill_rect(&c.s, gfx_surface_rect(&c.s), 0);
                kui_scrollbar_paint(&c.s, &sb, INT32_MAX, 0, dark, 400);
                kui_scrollbar_paint(&c.s, &sb, 0, 0, NULL, 400);
            }
    free(c.pixels);
    struct kui_scrollbar bad = sb_make(0, 0, 12, 100, 300, 100, 0);
    bad.size = 4;
    CHECK(gfx_rect_empty(kui_scrollbar_thumb(&bad, 100)) &&
          sb_did(&bad, KUI_WHAT_DOWN, 5, 5, 1) == 0, "a wrong size: no bar");
    CHECK(kui_scrollbar_pointer(NULL, NULL, 0, 0, 100) == 0, "NULL: nothing");
    CHECK(kui_version_minor() >= 4, "1.4");
}

/* TK7: KUI_TELL_SIZE. The size reaches update before the frame is drawn
 * (kui_app_frame describes it again), again only when it changes, and
 * never to a custom without the flag (Disks' close button has a .msg). */
struct size_state {
    int32_t w, h;                       /* told */
    int     told, plain, views;
    int32_t seen_w;                     /* what the last view saw */
};

static void size_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    struct size_state *st = (struct size_state *)(uintptr_t)state;
    static const struct kui_painter pa = { 0 };
    st->views++;
    st->seen_w = st->w;
    kui_row(ui, KUI_KEY("r"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_custom(ui, KUI_KEY("grid"), .width = KUI_GROW, .height = KUI_GROW, .painter = &pa,
                   .msg = 1, .flags = KUI_TELL_SIZE);
        kui_custom(ui, KUI_KEY("plain"), .width = KUI_FIXED(40), .height = KUI_GROW,
                   .painter = &pa, .msg = 2);
    }
}

static void size_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app;
    (void)user;
    struct size_state *st = state;
    if (m->msg == 2)
        st->plain++;
    if (m->msg == 1 && m->what == KUI_WHAT_SIZE) {
        st->w = (int32_t)m->value;
        st->h = (int32_t)m->last;
        st->told++;
    }
}

/* TK7: KUI_ARROWS_OUT. A song list leaves the plain arrows and Space to
 * the program (Music: seek and volume), keeps PgDn and Enter, and the flag
 * means nothing on a several-at-once list (or anything else). */
static uint32_t arrows_key(kui_ui *ui, uint32_t key, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = mods };
    return kui_event(ui, &e);
}

static void arrows_view(kui_ui *ui, uint32_t flags, int32_t value)
{
    kui_begin(ui, 300, 200);
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("l"), .width = KUI_GROW, .height = KUI_GROW, .count = 50,
             .value = value, .msg = 3, .flags = flags)
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("i", i), .checked = (int32_t)i == value)
                kui_text(ui, "row", KUI_KEY("t"));
    kui_end(ui);
}

/* 24 December 2026 (the owner on Music's albums): the bar of kui's own
 * scroll containers takes the pointer - near it widens, the thumb drags,
 * the track pages - and the content under it keeps its clicks when there
 * is nothing to scroll; a press on the bar chooses no item; a list whose
 * size changed (more tiles across) is described again so the items now
 * in sight are there (ui->list_short). */
static uint32_t cb_count;

static void cb_frame(kui_ui *ui, int32_t lw, uint16_t pad_right)
{
    struct kui_range in;
    kui_begin(ui, 700, 400);
    kui_list(ui, in, KUI_KEY("t"), .variant = KUI_LIST_TILES, .width = KUI_FIXED(lw),
             .height = KUI_FIXED(300), .count = cb_count, .item_width = 100,
             .item_height = 50, .gap = 20, .msg = 3, .pad = { .right = pad_right })
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(ui, KUI_KEY_N("i", i), .value = (int32_t)i);
    kui_end(ui);
}

static int32_t cb_scroll(kui_ui *ui)
{
    int32_t l = node_of(ui, kui_child_id(root_id(), kui_key("t")));
    return l == KUI_NONE ? -1 : ui->records.slots[ui->nodes[l].record].scroll_y;
}

static int cb_presses(kui_ui *ui, int64_t *value)
{
    int n = 0;
    struct kui_msg m;
    while (kui_message(ui, &m))
        if (m.msg == 3 && m.what == KUI_WHAT_PRESS) {
            n++;
            *value = m.value;
        }
    return n;
}

static void test_container_bar(const struct kui_theme *dark)
{
    kui_id list = kui_child_id(root_id(), kui_key("t"));
    kui_ui *ui = new_ui();
    kui_set_theme(ui, dark);
    cb_count = 60;                      /* 3 across (400 inside), 20 rows of 70 */
    cb_frame(ui, 424, 24);
    cb_frame(ui, 424, 24);
    struct gfx_rect lr = rect_of(ui, list);
    int32_t bx = lr.x + lr.w - 6;       /* on the bar (12 points of room) */
    struct canvas rest, near, inc;
    canvas_init(&rest, 700, 400);
    canvas_init(&near, 700, 400);
    canvas_init(&inc, 700, 400);
    kui_paint(ui, &rest.s, true);
    kui_paint(ui, &inc.s, true);
    /* near: the wider pill on its track, damage painted as everything */
    pointer(ui, KUI_EV_POINTER_MOVE, bx, lr.y + 150);
    CHECK(ui->bar_node == list && ui->bar.hot == KUI_SCROLLBAR_FORWARD,
          "bar: the pointer near it (hot %d)", (int)ui->bar.hot);
    check_incremental(ui, &inc, "bar: near");
    kui_paint(ui, &near.s, true);
    CHECK(memcmp(rest.pixels, near.pixels, 700u * 400u * 4u) != 0, "bar: near looks different");
    pointer(ui, KUI_EV_POINTER_MOVE, 690, 390);     /* off the list */
    CHECK(ui->bar_node == 0, "bar: left");
    check_incremental(ui, &inc, "bar: left");
    CHECK(memcmp(rest.pixels, inc.pixels, 700u * 400u * 4u) == 0, "bar: at rest again");
    /* the thumb dragged to the end: the last tile reachable */
    int64_t v = -1;
    (void)cb_presses(ui, &v);
    pointer(ui, KUI_EV_POINTER_MOVE, bx, lr.y + 10);
    pointer(ui, KUI_EV_POINTER_DOWN, bx, lr.y + 10);
    CHECK(ui->bar.dragging, "bar: the thumb taken");
    pointer(ui, KUI_EV_POINTER_MOVE, bx, lr.y + 160);
    int32_t mid = cb_scroll(ui);
    pointer(ui, KUI_EV_POINTER_MOVE, bx + 300, lr.y + lr.h + 900);  /* far outside */
    pointer(ui, KUI_EV_POINTER_UP, bx + 300, lr.y + lr.h + 900);
    CHECK(!ui->bar.dragging, "bar: let go");
    int32_t most = 20 * 70 - 20 - 300;
    CHECK(mid > 0 && mid < most && cb_scroll(ui) == most, "bar: dragged (%d, then %d of %d)",
          mid, cb_scroll(ui), most);
    CHECK(cb_presses(ui, &v) == 0, "bar: the drag chose nothing");
    cb_frame(ui, 424, 24);
    struct gfx_rect last = rect_of(ui, kui_child_id(list, kui_key_n("i", 59)));
    CHECK(last.w == 100 && last.y >= lr.y && last.y + last.h <= lr.y + lr.h,
          "bar: the last tile in sight at the end " RECT_FMT, RECT_ARGS(last));
    /* the track above the thumb pages back by what is in sight */
    pointer(ui, KUI_EV_POINTER_MOVE, bx, lr.y + 4);
    pointer(ui, KUI_EV_POINTER_DOWN, bx, lr.y + 4);
    pointer(ui, KUI_EV_POINTER_UP, bx, lr.y + 4);
    CHECK(cb_scroll(ui) == most - 300, "bar: a page back (%d)", cb_scroll(ui));
    CHECK(cb_presses(ui, &v) == 0, "bar: the page chose nothing");
    /* a tile left of the bar still takes its click */
    cb_frame(ui, 424, 24);
    struct gfx_rect some = rect_of(ui, kui_child_id(list, kui_key_n("i", 40)));
    click(ui, some);
    CHECK(cb_presses(ui, &v) == 1 && v == 40, "bar: a tile's click (%lld)", (long long)v);
    /* wider: four across; the frame described with three is short */
    cb_frame(ui, 544, 24);
    CHECK(ui->list_short, "bar: four across now: describe again");
    cb_frame(ui, 544, 24);
    CHECK(!ui->list_short, "bar: described with four");
    lr = rect_of(ui, list);
    int32_t s4 = cb_scroll(ui);
    bool all = true;
    for (uint32_t i = 0; i < 60; i++) {
        int64_t top = 0 + (int64_t)(i / 4) * 70 - s4;
        if (top >= 0 && top + 50 <= 300)
            all &= rect_of(ui, kui_child_id(list, kui_key_n("i", i))).w == 100;
    }
    CHECK(all, "bar: every tile in sight described at four across (scroll %d)", s4);
    free(rest.pixels);
    free(near.pixels);
    free(inc.pixels);
    kui_destroy(ui);

    /* nothing to scroll: the bar's room is the content's */
    ui = new_ui();
    cb_count = 3;
    cb_frame(ui, 340, 0);               /* (inside 340: tiles to 340) */
    cb_frame(ui, 340, 0);
    lr = rect_of(ui, list);
    struct gfx_rect t2 = rect_of(ui, kui_child_id(list, kui_key_n("i", 2)));
    CHECK(t2.x + t2.w > lr.x + lr.w - 12, "bar: the third tile reaches the bar's room");
    pointer(ui, KUI_EV_POINTER_MOVE, t2.x + t2.w - 3, t2.y + 10);
    pointer(ui, KUI_EV_POINTER_DOWN, t2.x + t2.w - 3, t2.y + 10);
    pointer(ui, KUI_EV_POINTER_UP, t2.x + t2.w - 3, t2.y + 10);
    CHECK(cb_presses(ui, &v) == 1 && v == 2 && ui->bar_node == 0,
          "bar: none, so the tile under its room takes the click");
    kui_destroy(ui);

    /* a modal dialog over a list keeps the list's bar out of reach */
    ui = new_ui();
    cb_count = 60;
    for (int pass = 0; pass < 2; pass++) {
        struct kui_range in;
        kui_begin(ui, 700, 400);
        kui_list(ui, in, KUI_KEY("t"), .variant = KUI_LIST_TILES, .width = KUI_FIXED(424),
                 .height = KUI_FIXED(300), .count = cb_count, .item_width = 100,
                 .item_height = 50, .gap = 20, .msg = 3)
            for (uint32_t i = in.first; i < in.first + in.count; i++)
                kui_item(ui, KUI_KEY_N("i", i), .value = (int32_t)i);
        kui_dialog_open(ui, KUI_P(KUI_KEY("d"), .msg = 9), "Sure?");
        kui_text(ui, "A question", KUI_KEY("q"));
        kui_close(ui);
        kui_end(ui);
    }
    lr = rect_of(ui, list);
    pointer(ui, KUI_EV_POINTER_MOVE, lr.x + lr.w - 6, lr.y + 10);
    pointer(ui, KUI_EV_POINTER_DOWN, lr.x + lr.w - 6, lr.y + 10);
    CHECK(ui->bar_node == 0 && !ui->bar.dragging, "bar: behind a dialog, out of reach");
    kui_destroy(ui);

    /* 1.6 KUI_WHEEL_PASSES: a row's tracked handle leaves the wheel to the
     * list (Music's queue); without the flag the handle takes it, as before */
    for (int passes = 0; passes <= 1; passes++) {
        static const struct kui_painter none = { 0 };
        ui = new_ui();
        for (int pass = 0; pass < 2; pass++) {
            struct kui_range in;
            kui_begin(ui, 400, 300);
            kui_list(ui, in, KUI_KEY("t"), .width = KUI_FIXED(300), .height = KUI_FIXED(200),
                     .count = 50, .item_height = 30, .msg = 3)
                for (uint32_t i = in.first; i < in.first + in.count; i++)
                    kui_item(ui, KUI_KEY_N("i", i), .value = (int32_t)i)
                        kui_custom(ui, KUI_KEY("grip"), .width = KUI_GROW, .height = KUI_GROW,
                                   .painter = &none, .msg = 40 + i,
                                   .flags = KUI_TRACK | (passes ? KUI_WHEEL_PASSES : 0));
            kui_end(ui);
        }
        lr = rect_of(ui, list);
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_WHEEL, .x = lr.x + 100,
                               .y = lr.y + 40, .delta = 2 };
        kui_event(ui, &e);
        int wheels = 0;
        struct kui_msg m;
        while (kui_message(ui, &m))
            wheels += m.what == KUI_WHAT_WHEEL;
        CHECK(passes ? cb_scroll(ui) > 0 && wheels == 0 : cb_scroll(ui) == 0 && wheels == 1,
              "wheel passes %d: scrolled %d, %d wheel messages", passes, cb_scroll(ui), wheels);
        kui_destroy(ui);
    }
}

static void test_arrows_out(void)
{
    kui_ui *ui = new_ui();
    kui_id list = kui_child_id(root_id(), kui_key("l"));
    arrows_view(ui, KUI_ARROWS_OUT, 5);
    CHECK(kui_act(ui, list, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "arrows: focus");
    struct kui_msg m;
    while (kui_message(ui, &m)) {
    }
    static const uint32_t out[] = { KUI_KEY_UP, KUI_KEY_DOWN, KUI_KEY_LEFT, KUI_KEY_RIGHT,
                                    KUI_KEY_SPACE };
    for (size_t k = 0; k < sizeof out / sizeof out[0]; k++) {
        uint32_t r = arrows_key(ui, out[k], 0);
        CHECK(!(r & KUI_HANDLED) && !kui_message(ui, &m), "arrows: key %u left to the program",
              out[k]);
    }
    arrows_key(ui, KUI_KEY_PAGE_DOWN, 0);
    CHECK(kui_message(ui, &m) && m.msg == 3 && m.value > 5, "arrows: PgDn is the list's");
    while (kui_message(ui, &m)) {
    }
    arrows_key(ui, KUI_KEY_ENTER, 0);
    CHECK(kui_message(ui, &m) && m.msg == 3 && m.what == KUI_WHAT_ACTIVATE && m.value == 5,
          "arrows: Enter is the list's");
    while (kui_message(ui, &m)) {
    }
    CHECK(!(arrows_key(ui, KUI_KEY_DOWN, KUI_MOD_SHIFT) & KUI_HANDLED),
          "arrows: Shift+Down (not the list's) too");
    kui_destroy(ui);

    /* without the flag, the list's as in 1.0 */
    ui = new_ui();
    arrows_view(ui, 0, 5);
    kui_act(ui, list, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    while (kui_message(ui, &m)) {
    }
    CHECK((arrows_key(ui, KUI_KEY_DOWN, 0) & KUI_HANDLED) && kui_message(ui, &m) &&
          m.msg == 3 && m.value == 6, "arrows: without the flag Down chooses");
    kui_destroy(ui);

    /* on a several-at-once list the flag is dropped */
    ui = new_ui();
    arrows_view(ui, KUI_ARROWS_OUT | KUI_MULTI, 5);
    kui_act(ui, list, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    while (kui_message(ui, &m)) {
    }
    CHECK(arrows_key(ui, KUI_KEY_DOWN, 0) & KUI_HANDLED, "arrows: not on a multi list");
    kui_destroy(ui);
}

/* TK7 (Files): KUI_DRAG_ITEMS. An item pressed and moved 6 points is
 * dragged (one KUI_WHAT_DRAG with the press's place, and its release
 * chooses nothing); a shorter move is still a click; the list's empty
 * room takes clicks (.value -1) and right-clicks (a menu, .value -1).
 * Without the flag, the 1.0 list. */
static void drag_items_view(kui_ui *ui, uint32_t flags)
{
    kui_begin(ui, 300, 200);
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("l"), .width = KUI_GROW, .height = KUI_GROW, .count = 3,
             .item_height = 28, .value = 0, .msg = 3, .flags = flags)
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(ui, .value = (int32_t)i, KUI_KEY_N("i", i))
                kui_text(ui, "row", KUI_KEY("t"));
    kui_end(ui);
}

static void button_event(kui_ui *ui, uint32_t kind, int32_t x, int32_t y, uint32_t button,
                         uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = kind, .x = x, .y = y, .button = button,
                           .modifiers = mods };
    kui_event(ui, &e);
}

static void test_drag_items(void)
{
    kui_ui *ui = new_ui();
    kui_id list = kui_child_id(root_id(), kui_key("l"));
    drag_items_view(ui, KUI_DRAG_ITEMS | KUI_MULTI);
    struct gfx_rect r1 = rect_of(ui, kui_child_id(list, kui_key_n("i", 1)));
    int32_t x = r1.x + 20, y = r1.y + r1.h / 2;
    struct kui_msg m;
    while (kui_message(ui, &m)) {
    }
    /* a drag: one message, from where the press was, Ctrl kept */
    button_event(ui, KUI_EV_POINTER_DOWN, x, y, 1, KUI_MOD_CTRL);
    button_event(ui, KUI_EV_POINTER_MOVE, x + 3, y, 1, 0);
    CHECK(!kui_message(ui, &m), "drag: 3 points is no drag yet");
    button_event(ui, KUI_EV_POINTER_MOVE, x + 10, y + 2, 1, 0);
    CHECK(kui_message(ui, &m) && m.msg == 3 && m.what == KUI_WHAT_DRAG && m.value == 1 &&
          m.x == x && m.y == y && m.modifiers == KUI_MOD_CTRL && m.element == list,
          "drag: item 1 dragged (what %u value %lld)", m.what, (long long)m.value);
    button_event(ui, KUI_EV_POINTER_MOVE, x + 30, y + 5, 1, 0);
    button_event(ui, KUI_EV_POINTER_UP, x + 30, y + 5, 1, 0);
    CHECK(!kui_message(ui, &m), "drag: one message, and the release chooses nothing");
    /* a short move is a click (chosen on the release, as before) */
    button_event(ui, KUI_EV_POINTER_DOWN, x, y, 1, 0);
    button_event(ui, KUI_EV_POINTER_MOVE, x + 2, y + 1, 1, 0);
    button_event(ui, KUI_EV_POINTER_UP, x + 2, y + 1, 1, 0);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_PRESS && m.value == 1,
          "drag: a short move is a click");
    while (kui_message(ui, &m)) {
    }
    /* the empty room: a click, then a right-click */
    button_event(ui, KUI_EV_POINTER_DOWN, 150, 190, 1, 0);
    button_event(ui, KUI_EV_POINTER_UP, 150, 190, 1, 0);
    CHECK(kui_message(ui, &m) && m.msg == 3 && m.what == KUI_WHAT_PRESS && m.value == -1,
          "drag: a click on the empty room (value %lld)", (long long)m.value);
    CHECK(kui_focused(ui) == list, "drag: the list took the keys");
    button_event(ui, KUI_EV_POINTER_DOWN, 150, 190, 3, 0);
    CHECK(kui_message(ui, &m) && m.msg == 3 && m.what == KUI_WHAT_MENU && m.value == -1 &&
          m.x == 150 && m.y == 190, "drag: a right-click on the empty room asks for a menu");
    while (kui_message(ui, &m)) {
    }
    /* an item's right-click is still about the item */
    button_event(ui, KUI_EV_POINTER_DOWN, x, y, 3, 0);
    CHECK(kui_message(ui, &m) && m.what == KUI_WHAT_MENU && m.value == 1,
          "drag: an item's right-click");
    kui_destroy(ui);

    /* without the flag: no drag, and the empty room takes nothing */
    ui = new_ui();
    drag_items_view(ui, KUI_MULTI);
    while (kui_message(ui, &m)) {
    }
    button_event(ui, KUI_EV_POINTER_DOWN, x, y, 1, 0);
    button_event(ui, KUI_EV_POINTER_MOVE, x + 40, y, 1, 0);
    CHECK(!kui_message(ui, &m), "drag: not without the flag");
    button_event(ui, KUI_EV_POINTER_UP, x + 40, y, 1, 0);
    while (kui_message(ui, &m)) {
    }
    button_event(ui, KUI_EV_POINTER_DOWN, 150, 190, 1, 0);
    button_event(ui, KUI_EV_POINTER_UP, 150, 190, 1, 0);
    CHECK(!kui_message(ui, &m), "drag: the empty room is no target without the flag");
    kui_destroy(ui);
}

/* TK7 (Files): kui_text_select chooses part of a field's text - before
 * the field is drawn (a rename box just opened: done at kui_end) and
 * after - kept to the text and to whole characters; typing replaces it. */
static void select_view(kui_ui *ui, const char *text)
{
    kui_begin(ui, 300, 100);
    kui_field(ui, text, KUI_KEY("f"), .msg = 4, .width = KUI_GROW);
    kui_end(ui);
}

static void test_text_select(void)
{
    kui_ui *ui = new_ui();
    kui_id f = kui_child_id(root_id(), kui_key("f"));
    CHECK(kui_text_select(ui, f, 0, 5) == 0, "select: before it is drawn");
    select_view(ui, "notes.txt");
    CHECK(kui_act(ui, f, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "select: focus");
    select_view(ui, "notes.txt");
    struct kui_msg m;
    while (kui_message(ui, &m)) {
    }
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = "plan",
                           .text_len = 4 };
    kui_event(ui, &e);
    bool got = false;
    while (kui_message(ui, &m))
        if (m.msg == 4 && m.text_len == 8 && memcmp(m.text, "plan.txt", 8) == 0)
            got = true;
    CHECK(got, "select: the name was chosen, not .txt");
    /* after: past the end is kept to the text; a character is not split */
    select_view(ui, "plan.txt");
    CHECK(kui_text_select(ui, f, 2, 400) == 0, "select: after");
    e.text = "X";
    e.text_len = 1;
    kui_event(ui, &e);
    got = false;
    while (kui_message(ui, &m))
        if (m.msg == 4 && m.text_len == 3 && memcmp(m.text, "plX", 3) == 0)
            got = true;
    CHECK(got, "select: [2, end) replaced");
    select_view(ui, "\xC3\xA9t\xC3\xA9");          /* "ete" with accents */
    kui_text_select(ui, f, 1, 4);           /* inside the first and last characters */
    e.text = "a";
    kui_event(ui, &e);
    got = false;
    while (kui_message(ui, &m))
        if (m.msg == 4 && m.text_len == 1 && m.text[0] == 'a')
            got = true;
    CHECK(got, "select: whole characters only");
    kui_destroy(ui);
}

/* 1.1 (TK7, Files): kui_focus_soon gives a box that is not drawn yet the
 * keyboard once it is (Ctrl+L's path box), at once one that is, and never
 * past a pop-up that has the keyboard. */
static void soon_view(kui_ui *ui, bool field, bool dialog)
{
    kui_begin(ui, 300, 200);
    kui_button(ui, "b", KUI_KEY("b"), .msg = 1);
    if (field)
        kui_field(ui, "", KUI_KEY("f"), .msg = 4, .width = KUI_GROW);
    if (dialog) {
        kui_dialog_open(ui, KUI_P(.key = kui_key("d"), .msg = 9, .width = KUI_FIXED(200),
                                  .height = KUI_FIXED(100)),
                        "Box");
        kui_button(ui, "ok", KUI_KEY("ok"), .msg = 2);
        kui_close(ui);
    }
    kui_end(ui);
}

static void test_focus_soon(void)
{
    kui_ui *ui = new_ui();
    kui_id b = kui_child_id(root_id(), kui_key("b"));
    kui_id f = kui_child_id(root_id(), kui_key("f"));
    CHECK(kui_focus_soon(NULL, f) == -EINVAL && kui_focus_soon(ui, 0) == -EINVAL,
          "focus soon: refuses nothing");
    soon_view(ui, false, false);
    CHECK(kui_act(ui, b, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "focus soon: button");
    CHECK(kui_focus_soon(ui, f) == 0, "focus soon: asked before the box is there");
    CHECK(kui_focused(ui) == b, "focus soon: nothing moves yet");
    soon_view(ui, true, false);
    CHECK(kui_focused(ui) == f, "focus soon: the box has the keys once drawn");
    soon_view(ui, true, false);
    CHECK(kui_act(ui, b, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0 && kui_focused(ui) == b,
          "focus soon: asked once only");
    CHECK(kui_focus_soon(ui, f) == 0 && kui_focused(ui) == f,
          "focus soon: at once when it is there");
    /* a box (dialog) over the window keeps the keyboard */
    soon_view(ui, true, true);
    kui_id inbox = kui_focused(ui);
    CHECK(inbox != f && inbox != 0, "focus soon: the dialog took the keys");
    CHECK(kui_focus_soon(ui, f) == 0, "focus soon: asked under a dialog");
    soon_view(ui, true, true);
    CHECK(kui_focused(ui) == inbox, "focus soon: not past the dialog");
    soon_view(ui, true, false);
    CHECK(kui_focused(ui) == f, "focus soon: given once the dialog closed");
    kui_destroy(ui);
}

/* 1.1 (TK7, Files): kui_list_reveal scrolls a list to an item of the
 * next frame (a folder read again keeps its selection in sight), and an
 * app's frame is described once more so that item is drawn at once. */
static uint32_t reveal_count = 100;
static uint32_t reveal_described;

static void reveal_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    reveal_described++;
    struct kui_range in;
    kui_list(ui, in, KUI_KEY("l"), .width = KUI_FIXED(200), .height = KUI_FIXED(200),
             .count = reveal_count, .item_height = 20, .msg = 3)
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(ui, KUI_KEY_N("i", i), .value = (int32_t)i);
}

static void reveal_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)a;
    (void)state;
    (void)m;
    (void)user;
}

static void test_list_reveal(void)
{
    kui_ui *ui = new_ui();
    kui_id list = kui_child_id(root_id(), kui_key("l"));
    kui_id far = kui_child_id(list, kui_key_n("i", 80));
    CHECK(kui_list_reveal(NULL, list, 1) == -EINVAL && kui_list_reveal(ui, 0, 1) == -EINVAL,
          "list reveal: refuses nothing");
    reveal_view(ui, NULL, NULL);        /* (no frame begun: just counts) */
    kui_begin(ui, 300, 300);
    reveal_view(ui, NULL, NULL);
    kui_end(ui);
    struct gfx_rect r;
    CHECK(!kui_rect_of(ui, far, &r), "list reveal: item 80 is out of sight");
    CHECK(kui_list_reveal(ui, list, 80) == 0, "list reveal: asked");
    kui_begin(ui, 300, 300);
    reveal_view(ui, NULL, NULL);
    kui_end(ui);
    kui_begin(ui, 300, 300);
    reveal_view(ui, NULL, NULL);
    kui_end(ui);
    CHECK(kui_rect_of(ui, far, &r) && r.y >= 0 && r.y + r.h <= 200,
          "list reveal: item 80 in sight after the next frame");
    /* past the count: dropped, nothing moves */
    reveal_count = 10;
    kui_begin(ui, 300, 300);            /* the shorter list settles first */
    reveal_view(ui, NULL, NULL);
    kui_end(ui);
    kui_begin(ui, 300, 300);
    reveal_view(ui, NULL, NULL);
    kui_end(ui);
    CHECK(kui_list_reveal(ui, list, 50) == 0, "list reveal: past the end asked");
    kui_begin(ui, 300, 300);
    reveal_view(ui, NULL, NULL);
    kui_end(ui);
    struct gfx_rect lr;
    CHECK(kui_rect_of(ui, list, &lr) && kui_rect_of(ui, kui_child_id(list, kui_key_n("i", 0)), &r) &&
          r.y == lr.y, "list reveal: past the end dropped (%d, list at %d)", r.y, lr.y);
    kui_destroy(ui);

    /* an app: the frame that scrolled is described again at once */
    reveal_count = 100;
    struct kui_app_def def = { .size = sizeof def, .view = reveal_view, .update = reveal_update };
    kui_app *a = NULL;
    CHECK(kui_app_create(&def, &a) == 0, "list reveal: the app");
    if (a == NULL)
        return;
    kui_app_frame(a, 300, 300);
    CHECK(kui_list_reveal(kui_app_ui(a), list, 90) == 0, "list reveal: asked in the app");
    reveal_described = 0;
    kui_app_frame(a, 300, 301);         /* (a new size: the frame is described) */
    CHECK(reveal_described == 2, "list reveal: described again once (%u)", reveal_described);
    CHECK(kui_rect_of(kui_app_ui(a), kui_child_id(list, kui_key_n("i", 90)), &r),
          "list reveal: item 90 drawn in that frame");
    kui_app_destroy(a);
}

/* TK7 (Music): a tiles list keeps its .gap across as well as down, and
 * Down moves by the tiles that fit with their gaps; a nav item keeps its
 * .detail for a template's DETAIL part (the queue's length). */
static void test_tile_gap_and_nav_detail(void)
{
    kui_ui *ui = new_ui();
    struct kui_range in;
    /* 400 wide: tiles of 100 with gaps of 20 fit 3 ((400 + 20) / 120) */
    kui_begin(ui, 400, 300);
    kui_list(ui, in, KUI_KEY("t"), .variant = KUI_LIST_TILES, .width = KUI_FIXED(400),
             .height = KUI_FIXED(300), .count = 9, .item_width = 100, .item_height = 50,
             .gap = 20, .msg = 3)
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(ui, KUI_KEY_N("i", i), .value = (int32_t)i);
    kui_end(ui);
    kui_id list = kui_child_id(root_id(), kui_key("t"));
    struct gfx_rect r0 = rect_of(ui, kui_child_id(list, kui_key_n("i", 0)));
    struct gfx_rect r1 = rect_of(ui, kui_child_id(list, kui_key_n("i", 1)));
    struct gfx_rect r3 = rect_of(ui, kui_child_id(list, kui_key_n("i", 3)));
    CHECK(r1.x - r0.x == 120 && r0.w == 100, "tiles: 20 across (%d)", r1.x - r0.x);
    CHECK(r3.y - r0.y == 70 && r3.x == r0.x, "tiles: three a row, 20 down");
    CHECK(kui_act(ui, list, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0) == 0, "tiles: focus");
    struct kui_msg m;
    while (kui_message(ui, &m)) {
    }
    kui_begin(ui, 400, 300);
    kui_list(ui, in, KUI_KEY("t"), .variant = KUI_LIST_TILES, .width = KUI_FIXED(400),
             .height = KUI_FIXED(300), .count = 9, .item_width = 100, .item_height = 50,
             .gap = 20, .msg = 3, .value = 0)
        for (uint32_t i = in.first; i < in.first + in.count; i++)
            kui_item(ui, KUI_KEY_N("i", i), .value = (int32_t)i, .checked = i == 0);
    kui_end(ui);
    CHECK((key(ui, KUI_KEY_DOWN, 0) & KUI_MESSAGE) && kui_message(ui, &m) && m.value == 3,
          "tiles: Down is three on");
    kui_destroy(ui);

    /* the nav item's detail, through a template */
    ui = new_ui();
    const struct kui_template *base = kui_template_builtin(KUI_NAV, 0);
    CHECK(base != NULL && base->part_count == 2, "nav: the built-in template");
    if (base == NULL || base->part_count != 2) {
        kui_destroy(ui);
        return;
    }
    struct kui_part parts[3] = { base->parts[0], base->parts[1] };
    parts[2] = (struct kui_part){ .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_DETAIL,
                                  .props = { .size = sizeof(struct kui_props),
                                             .width = KUI_FIXED(40) } };
    struct kui_template t = { sizeof t, "nav-count", parts, 3 };
    uint32_t tid = 0;
    CHECK(kui_template_add(ui, &t, &tid) == 0, "nav: a template with the detail");
    kui_begin(ui, 300, 100);
    kui_nav(ui, "Queue", KUI_KEY("q"), .template_id = tid, .detail = "6", .msg = 1);
    kui_end(ui);
    kui_id nav = kui_child_id(root_id(), kui_key("q"));
    kui_id count = kui_child_id(kui_child_id(nav, kui_key_n("kui-part", 0)),
                                kui_key_n("kui-part", 2));
    int32_t at = kui__node_of(ui, count);
    CHECK(at != KUI_NONE && ui->nodes[at].text_len == 1 &&
          kui__text(ui, &ui->nodes[at])[0] == '6',
          "nav: the detail shown");
    kui_destroy(ui);
}

static void test_tell_size(void)
{
    static struct size_state st;
    struct kui_app_def def = { .size = sizeof def, .state = &st, .view = size_view,
                               .update = size_update };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "size: create");
    if (app == NULL)
        return;
    CHECK(kui_app_frame(app, 300, 200) == 0, "size: frame");
    CHECK(st.told == 1 && st.w == 260 && st.h == 200 && st.seen_w == 260 && st.views == 2,
          "size: told, and the frame described again with it");
    kui_app_frame(app, 300, 200);
    struct kui_event none = { .size = sizeof none };
    kui_app_event(app, &none);
    kui_app_frame(app, 300, 200);
    CHECK(st.told == 1 && st.views == 2, "size: the same size is not told again");
    kui_app_frame(app, 400, 150);
    CHECK(st.told == 2 && st.w == 360 && st.h == 150 && st.seen_w == 360, "size: a new size");
    CHECK(st.plain == 0, "size: a custom without the flag hears nothing");
    kui_app_destroy(app);
}

/* TK7 (1.1): KUI_ASKS_MENU. A control with a message and the flag asks for
 * a menu about itself (Task Manager's headers: the column chooser) by a
 * right-click, the Menu key, Shift+F10 and kui_act MENU; one without the
 * flag, or without a message, asks nothing - as in 1.0. And Insert is a
 * key with a name (a shortcut). */
static void test_asks_menu(void)
{
    kui_ui *ui = new_ui();
    kui_begin(ui, 400, 200);
    kui_row(ui, KUI_KEY("r"), .gap = 4) {
        kui_header(ui, "Name", KUI_KEY("h1"), .width = KUI_FIXED(100), .msg = 7, .value = 2,
                   .flags = KUI_ASKS_MENU);
        kui_header(ui, "PID", KUI_KEY("h2"), .width = KUI_FIXED(60), .msg = 8);
        kui_text(ui, "label", KUI_KEY("t"), .flags = KUI_ASKS_MENU);
    }
    CHECK(kui_end(ui) == 0, "asks: frame");
    kui_id row = kui_child_id(root_id(), kui_key("r"));
    kui_id h1 = kui_child_id(row, kui_key("h1")), h2 = kui_child_id(row, kui_key("h2"));
    kui_id t = kui_child_id(row, kui_key("t"));
    struct gfx_rect r1 = rect_of(ui, h1), r2 = rect_of(ui, h2);
    struct kui_msg m;
    while (kui_message(ui, &m))
        ;
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 3,
                           .x = r1.x + 7, .y = r1.y + 5 };
    kui_event(ui, &e);
    CHECK(kui_message(ui, &m) && m.msg == 7 && m.what == KUI_WHAT_MENU && m.value == 2 &&
          m.element == h1 && m.x == r1.x + 7 && m.y == r1.y + 5 &&
          m.source == KUI_SOURCE_PERSON, "asks: a right-click on the header");
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    while (kui_message(ui, &m))
        ;
    e = (struct kui_event){ .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 3,
                            .x = r2.x + 5, .y = r2.y + 5 };
    kui_event(ui, &e);
    bool asked = false;
    while (kui_message(ui, &m))
        asked |= m.what == KUI_WHAT_MENU;
    CHECK(!asked, "asks: not a header without the flag (1.0's)");
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    while (kui_message(ui, &m))
        ;
    CHECK(kui_act(ui, h1, KUI_ACT_MENU, KUI_SOURCE_AGENT, 9) == 0 && kui_message(ui, &m) &&
          m.msg == 7 && m.what == KUI_WHAT_MENU && m.agent == 9 &&
          m.x == r1.x && m.y == r1.y + r1.h, "asks: kui_act MENU, at its bottom left");
    CHECK(kui_act(ui, h2, KUI_ACT_MENU, KUI_SOURCE_AGENT, 9) == -ENOSYS,
          "asks: kui_act MENU on one that doesn't ask");
    CHECK(kui_act(ui, t, KUI_ACT_MENU, KUI_SOURCE_PROGRAM, 0) == -ENOSYS,
          "asks: no message, no menu");
    CHECK(kui_act(ui, h1, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0) == 0, "asks: focus");
    while (kui_message(ui, &m))
        ;
    struct kui_event k = { .size = sizeof k, .kind = KUI_EV_KEY_DOWN, .key = KUI_KEY_MENU };
    kui_event(ui, &k);
    CHECK(kui_message(ui, &m) && m.msg == 7 && m.what == KUI_WHAT_MENU &&
          m.y == r1.y + r1.h, "asks: the Menu key");
    k.key = KUI_KEY_F10;
    k.modifiers = KUI_MOD_SHIFT;
    kui_event(ui, &k);
    CHECK(kui_message(ui, &m) && m.msg == 7 && m.what == KUI_WHAT_MENU, "asks: Shift+F10");
    kui_destroy(ui);

    /* A container that asks (Files' empty-folder column): a right-click on
     * the text inside it asks the column; a button inside it still answers
     * for itself; a column without a message asks nothing (30 December
     * 2026: no menu opened in an empty folder). */
    ui = new_ui();
    kui_begin(ui, 400, 200);
    kui_column(ui, KUI_KEY("c"), .width = KUI_GROW, .height = KUI_GROW, .msg = 5, .value = -1,
               .flags = KUI_ASKS_MENU) {
        kui_text(ui, "This folder is empty", KUI_KEY("t"), .height = KUI_FIXED(30));
        kui_button(ui, "Go", KUI_KEY("b"), .msg = 6, .width = KUI_FIXED(60));
        kui_column(ui, KUI_KEY("quiet"), .height = KUI_FIXED(30), .flags = KUI_ASKS_MENU) {
            kui_text(ui, "no message", KUI_KEY("q"));
        }
    }
    CHECK(kui_end(ui) == 0, "asks: container frame");
    kui_id col = kui_child_id(root_id(), kui_key("c"));
    struct gfx_rect rt = rect_of(ui, kui_child_id(col, kui_key("t")));
    struct gfx_rect rb = rect_of(ui, kui_child_id(col, kui_key("b")));
    while (kui_message(ui, &m))
        ;
    e = (struct kui_event){ .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 3,
                            .x = rt.x + 3, .y = rt.y + 3 };
    kui_event(ui, &e);
    CHECK(kui_message(ui, &m) && m.msg == 5 && m.what == KUI_WHAT_MENU && m.value == -1 &&
          m.element == col, "asks: a right-click on the text asks its column");
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    while (kui_message(ui, &m))
        ;
    e = (struct kui_event){ .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 3,
                            .x = rb.x + 3, .y = rb.y + 3 };
    kui_event(ui, &e);
    asked = false;
    while (kui_message(ui, &m))
        asked |= m.what == KUI_WHAT_MENU && m.msg == 5;
    CHECK(!asked, "asks: a button inside answers for itself, not the column");
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    while (kui_message(ui, &m))
        ;
    kui_destroy(ui);

    char out[32];
    uint32_t back = 0;
    CHECK(kui_shortcut_name(KUI_SHORTCUT(0, KUI_KEY_INSERT), out, sizeof out) > 0 &&
          strcmp(out, "Insert") == 0 && kui_shortcut_parse(out, strlen(out), &back) &&
          back == KUI_SHORTCUT(0, KUI_KEY_INSERT), "Insert: a key with a name");
}

/* K572: a segment drawn by the program's own template gets no hairline
 * from kui between two unchosen neighbours (the template owns its look);
 * the built-in segments keep it, so the decided look and its pictures
 * stay as they were. A template that sets no background leaves the
 * track's ground, so a hairline would be the only difference at the
 * boundary. */
static void test_segment_template_owns_hairline(void)
{
    static const struct kui_part parts[] = {
        { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
          .props = { .size = sizeof(struct kui_props), .height = KUI_FIXED(28),
                     .pad = { .left = 14, .right = 14 } } },
        { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
          .props = { .size = sizeof(struct kui_props), .width = KUI_GROW,
                     .height = KUI_GROW, .text_align = KUI_CENTER } },
    };
    for (int mine = 0; mine <= 2; mine++) {      /* 0 built-in, 1 all mine, 2 only the first */
        kui_ui *ui = new_ui();
        uint32_t id = 0;
        struct kui_template t = { .size = sizeof t, .name = "flat", .parts = parts,
                                  .part_count = 2 };
        CHECK(kui_template_add(ui, &t, &id) == 0, "the flat template");
        kui_id root = kui_child_id(0, kui_key("kui-root"));
        kui_id b = kui_child_id(kui_child_id(root, kui_key("seg")), kui_key("b"));
        kui_begin(ui, 400, 80);
        kui_segmented(ui, KUI_KEY("seg")) {
            kui_segment(ui, "Alpha", KUI_KEY("a"), .msg = 1, .width = KUI_FIXED(100),
                        .template_id = mine ? id : 0);
            kui_segment(ui, "Beta", KUI_KEY("b"), .msg = 1, .width = KUI_FIXED(100),
                        .template_id = mine == 1 ? id : 0);
            kui_segment(ui, "Gamma", KUI_KEY("c"), .msg = 1, .width = KUI_FIXED(100),
                        .checked = true, .template_id = mine == 1 ? id : 0);
        }
        CHECK(kui_end(ui) == 0, "segments %d", mine);
        struct canvas cv;
        canvas_init(&cv, 400, 80);
        kui_paint(ui, &cv.s, true);
        struct gfx_rect r = rect_of(ui, b);
        int32_t y = r.y + r.h / 2;
        uint32_t edge = cv.pixels[y * 400 + r.x], inside = cv.pixels[y * 400 + r.x + 4];
        if (mine == 0)
            CHECK(edge != inside, "built-in: the hairline between Alpha and Beta (%08x)", edge);
        else
            CHECK(edge == inside, "template %d: no hairline from kui (%08x, %08x)", mine, edge,
                  inside);
        free(cv.pixels);
        kui_destroy(ui);
    }
}

/* K566: kui_act_value on spin boxes: the spin box's own rules (typed
 * text is clamped, never moved onto .step), a time picker kept to a day,
 * and the refusals a slider has (disabled, no message, person-only). */
static void test_spin_box_value(void)
{
    kui_ui *ui = new_ui();
    kui_id root = kui_child_id(0, kui_key("kui-root"));
    kui_id five = kui_child_id(root, kui_key("five")), time = kui_child_id(root, kui_key("t"));
    kui_id off = kui_child_id(root, kui_key("off")), mute = kui_child_id(root, kui_key("mute"));
    kui_id mine = kui_child_id(root, kui_key("mine"));
    for (int pass = 0; pass < 2; pass++) {
        kui_begin(ui, 400, 300);
        kui_spinbox(ui, KUI_KEY("five"), .value = 10, .min = 0, .max = 100, .step = 5,
                    .msg = 1, .name = "Five");
        kui_time_picker(ui, KUI_KEY("t"), .value = 60, .step = 15, .msg = 2, .name = "Time");
        kui_spinbox(ui, KUI_KEY("off"), .value = 1, .max = 9, .msg = 3, .flags = KUI_DISABLED);
        kui_spinbox(ui, KUI_KEY("mute"), .value = 1, .max = 9);
        kui_spinbox(ui, KUI_KEY("mine"), .value = 1, .max = 9, .msg = 4,
                    .flags = KUI_PERSON_ONLY);
        CHECK(kui_end(ui) == 0, "spin boxes");
    }
    struct kui_msg m;
    CHECK(kui_act_value(ui, five, 37, KUI_SOURCE_AGENT, 2) == 0 && kui_message(ui, &m) &&
          m.msg == 1 && m.value == 37, "not moved onto the step, as typed: %lld",
          (long long)m.value);
    CHECK(kui_act_value(ui, five, 37, KUI_SOURCE_PROGRAM, 0) == 0 && kui_message(ui, &m) &&
          m.source == KUI_SOURCE_PROGRAM && m.agent == 0, "the program's own");
    CHECK(kui_act_value(ui, time, 5000, KUI_SOURCE_AGENT, 2) == 0 && kui_message(ui, &m) &&
          m.msg == 2 && m.value == 23 * 60 + 59, "a time kept to the day: %lld",
          (long long)m.value);
    CHECK(kui_act_value(ui, time, -1, KUI_SOURCE_AGENT, 2) == 0 && kui_message(ui, &m) &&
          m.value == 0, "a time from midnight: %lld", (long long)m.value);
    CHECK(kui_act_value(ui, off, 3, KUI_SOURCE_AGENT, 2) == -EPERM, "a disabled spin box");
    CHECK(kui_act_value(ui, mute, 3, KUI_SOURCE_AGENT, 2) == -ENOSYS, "one with no message");
    CHECK(kui_act_value(ui, mine, 3, KUI_SOURCE_AGENT, 2) < 0 && !kui_message(ui, &m),
          "the person's alone");
    CHECK(kui_act_value(ui, mine, 3, KUI_SOURCE_PERSON, 0) == 0 && kui_message(ui, &m) &&
          m.value == 3, "the person may");
    /* a full queue is said, not lost quietly */
    int r = 0;
    for (int k = 0; k < 100000 && r == 0; k++)
        r = kui_act_value(ui, five, k % 100, KUI_SOURCE_PROGRAM, 0);
    CHECK(r == -ENOSPC, "a full queue: %d", r);
    kui_destroy(ui);
}

/* -------------------------------------------------- audit 15 (kui) -- */

/* F1: a password box with no .name is never named by its text - not in
 * the meaning tree, not by kui_inspect; its placeholder names it, if any. */
static void a15_password_frame(kui_ui *ui, const char *placeholder)
{
    kui_begin(ui, 300, 120);
    kui_column(ui, KUI_KEY("root")) {
        kui_password(ui, "hunter2", KUI_KEY("pw"), .msg = 2, .placeholder = placeholder);
    }
    CHECK(kui_end(ui) == 0, "the password frame");
}

static void a15_password_name(void)
{
    static char text[1 << 14];
    kui_ui *ui = new_ui();
    a15_password_frame(ui, NULL);
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "password id=") != NULL && strstr(text, "hunter2") == NULL,
          "F1: an unnamed password in the meaning tree:\n%s", text);
    kui_id pw = kui_child_id(kui_child_id(root_id(), kui_key("root")), kui_key("pw"));
    kui_set_inspect(ui, true);
    char *facts = NULL;
    size_t length = 0;
    CHECK(kui_inspect(ui, pw, &facts, &length) == 0 && facts != NULL, "F1: inspect it");
    if (facts != NULL) {
        CHECK(strstr(facts, "hunter2") == NULL, "F1: an unnamed password inspected:\n%s", facts);
        free(facts);
    }
    a15_password_frame(ui, "Wi-Fi key");
    kui_meaning(ui, text, sizeof text);
    CHECK(strstr(text, "name=\"Wi-Fi key\"") != NULL && strstr(text, "hunter2") == NULL,
          "F1: named by its placeholder:\n%s", text);
    kui_destroy(ui);
}

/* F2: a click maps to the nearest character (the same as before the one-
 * walk rewrite: ties to the earlier one), in a field, a password's dots
 * and a text area's later line; and fast in a long line. */
static uint32_t a15_caret_after_click(kui_ui *ui, kui_id id, int32_t dx, int32_t dy)
{
    struct gfx_rect r = rect_of(ui, id);
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_DOWN, .button = 1,
                           .x = r.x + dx, .y = r.y + dy };
    kui_event(ui, &e);
    e.kind = KUI_EV_POINTER_UP;
    kui_event(ui, &e);
    int32_t i = kui__node_of(ui, id);
    const struct kui_edit *ed = i != KUI_NONE ? kui__edit_of(ui, i) : NULL;
    return ed != NULL ? ed->caret : UINT32_MAX;
}

static char a15_long[60001];

static void a15_click_frame(kui_ui *ui, const char *field, const char *area)
{
    kui_begin(ui, 640, 300);
    kui_column(ui, KUI_KEY("root"), .width = KUI_GROW) {
        kui_field(ui, field, KUI_KEY("f"), .width = KUI_GROW, .msg = 1);
        kui_password(ui, "secret", KUI_KEY("p"), .name = "Key", .width = KUI_GROW, .msg = 1);
        kui_textarea(ui, area, KUI_KEY("a"), .width = KUI_GROW, .height = KUI_FIXED(120),
                     .msg = 1, .max_length = KUI_TEXT_MAX);
    }
    CHECK(kui_end(ui) == 0, "the click frame");
}

static void a15_click(void)
{
    kui_ui *ui = new_ui();
    a15_click_frame(ui, "hello world", "first\nsecond line");
    kui_id root = kui_child_id(root_id(), kui_key("root"));
    kui_id f = kui_child_id(root, kui_key("f")), p = kui_child_id(root, kui_key("p"));
    kui_id a = kui_child_id(root, kui_key("a"));
    a15_caret_after_click(ui, f, 5, 5);     /* the editing states are made */
    a15_caret_after_click(ui, p, 5, 5);
    a15_caret_after_click(ui, a, 5, 5);
    a15_click_frame(ui, "hello world", "first\nsecond line");
    /* each answer against a brute measure from the editor's own font */
    int32_t fi = kui__node_of(ui, f);
    int32_t editor = KUI_NONE;
    for (int32_t i = fi + 1; i < (int32_t)ui->node_count && ui->nodes[i].owner == fi; i++)
        if (ui->nodes[i].kind == KUI_EDITOR)
            editor = i;
    CHECK(editor != KUI_NONE, "F2: the field's editor");
    if (editor != KUI_NONE) {
        const struct gfx_font *font = kui__font(ui, &ui->nodes[editor]);
        int32_t base = ui->nodes[editor].r.x - rect_of(ui, f).x;
        const char *t = "hello world";
        for (int32_t x = -3; x < gfx_text_width(font, t) + 6; x++) {
            uint32_t best = 0;
            int32_t gap = x < 0 ? -x : x;
            for (uint32_t k = 1; k <= 11; k++) {
                int32_t g = gfx_text_width_n(font, t, k) - x;
                g = g < 0 ? -g : g;
                if (g < gap) {
                    gap = g;
                    best = k;
                }
            }
            uint32_t got = a15_caret_after_click(ui, f, base + x, 5);
            CHECK(got == best, "F2: x %d gives byte %u, not %u", (int)x, got, best);
        }
    }
    /* dots: each a fixed width, the nearest edge */
    uint32_t dots = a15_caret_after_click(ui, p, rect_of(ui, p).w - 4, 5);
    CHECK(dots <= 6, "F2: a click right of the dots: %u", dots);
    /* the text area's second line: from that line's start */
    uint32_t second = a15_caret_after_click(ui, a, 6, 26);
    CHECK(second >= 6 && second <= 7, "F2: the second line's first characters: %u", second);
    /* a 60 000-character line: its end in sight, a click there is quick */
    for (size_t i = 0; i < sizeof a15_long - 1; i++)
        a15_long[i] = (char)('a' + (char)(i % 26));
    a15_click_frame(ui, "x", a15_long);
    kui_act(ui, a, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key(ui, KUI_KEY_END, KUI_MOD_CTRL);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint32_t at = a15_caret_after_click(ui, a, rect_of(ui, a).w - 30, 10);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    int64_t ms = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    CHECK(at > 59000 && at <= 60000, "F2: the click near the end: byte %u", at);
    /* the quadratic walk took about 4 s here (ASan); one walk, a few ms */
    CHECK(ms < 250, "F2: a click in a 60 000-character line took %lld ms", (long long)ms);
    kui_destroy(ui);
}

/* F3 (and F10 through the app): undo keeps the person's typing and an
 * agent's change to the same box apart, and names each. */
struct a15_note { char text[64]; };

static void a15_note_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct a15_note *s = state;
    kui_field(ui, s->text, KUI_KEY("note"), .name = "Note", .msg = 1);
}

static void a15_note_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct a15_note *s = state;
    if (m->msg == 1 && m->text != NULL && m->text_len < sizeof s->text) {
        memcpy(s->text, m->text, m->text_len);
        s->text[m->text_len] = '\0';
        kui_undoable(app);
    }
}

static void a15_undo_attribution(void)
{
    static struct a15_note note;
    memset(&note, 0, sizeof note);
    struct kui_app_def def = { .size = sizeof def, .state = &note, .state_size = sizeof note,
                               .view = a15_note_view, .update = a15_note_update };
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "F3: app");
    if (app == NULL)
        return;
    kui_app_frame(app, 300, 80);
    kui_ui *ui = kui_app_ui(app);
    kui_id id = find_by_name(ui, "textbox", "Note");
    kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    type_into(app, "ab");
    CHECK(kui_act_text(ui, id, "abX", 3, KUI_SOURCE_AGENT, 7) == 0, "F3: the agent writes");
    kui_app_tick(app, 100);
    kui_app_frame(app, 300, 80);
    struct kui_undo_info top;
    CHECK(strcmp(note.text, "abX") == 0, "F3: the agent's text: %s", note.text);
    CHECK(kui_undo_peek(app, false, &top) && top.source == KUI_SOURCE_AGENT && top.agent == 7,
          "F3: the newest step is the agent's (source %u agent %u)", top.source, top.agent);
    CHECK(kui_undo(app) == 0 && strcmp(note.text, "ab") == 0,
          "F3: undo takes back the agent's change alone: \"%s\"", note.text);
    CHECK(kui_undo_peek(app, false, &top) && top.source == KUI_SOURCE_PERSON,
          "F3: then the person's typing");
    kui_app_frame(app, 300, 80);
    /* the person types after the agent: a step of the person's again */
    CHECK(kui_redo(app) == 0 && strcmp(note.text, "abX") == 0, "F3: redo");
    kui_app_frame(app, 300, 80);
    type_into(app, "Y");
    CHECK(kui_undo_peek(app, false, &top) && top.source == KUI_SOURCE_PERSON,
          "F3: the person's typing after it is the person's step");
    CHECK(kui_undo(app) == 0 && strcmp(note.text, "abX") == 0,
          "F3: and undone alone: \"%s\"", note.text);
    kui_app_destroy(app);
}

/* F10: a waiting message of the person's never carries an agent's text,
 * nor the agent's the person's, however late the program takes them. */
static void a15_late_messages(void)
{
    kui_ui *ui = new_ui();
    kui_begin(ui, 300, 80);
    kui_field(ui, "", KUI_KEY("f"), .name = "Field", .msg = 1);
    CHECK(kui_end(ui) == 0, "F10: frame");
    kui_id id = find_by_name(ui, "textbox", "Field");
    kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    type(ui, "a");
    type(ui, "b");                       /* two of the person's, waiting */
    CHECK(kui_act_text(ui, id, "XYZ", 3, KUI_SOURCE_AGENT, 5) == 0, "F10: the agent writes");
    type(ui, "Q");                       /* the person again, after it */
    struct kui_msg m;
    char got[4][16];
    uint32_t src[4], n = 0;
    while (n < 4 && kui_message(ui, &m)) {
        snprintf(got[n], sizeof got[n], "%.*s", (int)m.text_len, m.text);
        src[n++] = m.source;
    }
    CHECK(n == 4, "F10: four messages: %u", n);
    if (n == 4) {
        CHECK(src[0] == KUI_SOURCE_PERSON && strcmp(got[0], "ab") == 0 &&
              src[1] == KUI_SOURCE_PERSON && strcmp(got[1], "ab") == 0,
              "F10: the person's waiting messages give the person's text: \"%s\" \"%s\"",
              got[0], got[1]);
        CHECK(src[2] == KUI_SOURCE_AGENT && strcmp(got[2], "XYZ") == 0,
              "F10: the agent's gives the agent's: \"%s\"", got[2]);
        CHECK(src[3] == KUI_SOURCE_PERSON && strstr(got[3], "Q") != NULL,
              "F10: the person's after it: \"%s\"", got[3]);
    }
    kui_destroy(ui);
}

/* K1344: a taken message's text that points into the box's own buffer
 * stays as it was until the next event or kui_end, though an agent's
 * kui_act_text writes the box meanwhile - a longer text (the buffer must
 * grow and move: under ASan a read of the freed block fails) or a shorter
 * one (written in place, it would change the taken text). */
static void k1344_taken_text_stays(void)
{
    kui_ui *ui = new_ui();
    kui_begin(ui, 300, 80);
    kui_field(ui, "", KUI_KEY("f"), .name = "Field", .msg = 1, .max_length = 200);
    CHECK(kui_end(ui) == 0, "K1344: frame");
    kui_id id = find_by_name(ui, "textbox", "Field");
    kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    type(ui, "ab");
    struct kui_msg m;
    CHECK(kui_message(ui, &m) && m.source == KUI_SOURCE_PERSON && m.text_len == 2,
          "K1344: the person's message taken");
    char longer[121];
    memset(longer, 'L', sizeof longer - 1);
    longer[sizeof longer - 1] = '\0';
    CHECK(kui_act_text(ui, id, longer, sizeof longer - 1, KUI_SOURCE_AGENT, 5) == 0,
          "K1344: the agent writes a longer text");
    CHECK(m.text_len == 2 && memcmp(m.text, "ab", 2) == 0 && m.text[2] == '\0',
          "K1344: the taken text is still the person's after a move");
    struct kui_msg a;
    CHECK(kui_message(ui, &a) && a.source == KUI_SOURCE_AGENT && a.text_len == 120,
          "K1344: the agent's message gives its own text");
    kui_begin(ui, 300, 80);             /* the program shows the agent's text */
    kui_field(ui, longer, KUI_KEY("f"), .name = "Field", .msg = 1, .max_length = 200);
    CHECK(kui_end(ui) == 0, "K1344: the next frame");
    /* the box's own text again (no other hand wrote it): taken, then an
     * agent writes in place */
    type(ui, "Q");
    struct kui_msg q;
    CHECK(kui_message(ui, &q) && q.text_len == 121, "K1344: the person types: %u", q.text_len);
    CHECK(kui_act_text(ui, id, "xy", 2, KUI_SOURCE_AGENT, 5) == 0, "K1344: a shorter text");
    CHECK(q.text_len == 121 && memcmp(q.text, longer, 120) == 0 && q.text[120] == 'Q',
          "K1344: the taken text unchanged by a write in place");
    while (kui_message(ui, &a)) {
    }
    kui_destroy(ui);
}

/* F11: a timer, a post and a task's post started by an agent's update
 * are the agent's; by the person's, the program's. */
enum { A15_GO = 1, A15_TIMER, A15_POST, A15_TASK_POST, A15_TASK_DONE };
struct a15_seen { uint32_t source[8], agent[8]; int got[8]; };
static kui_app *a15_app;

static void a15_go_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_button(ui, "Go", KUI_KEY("go"), .msg = A15_GO);
}

static int64_t a15_poster(void *data, const kui_task *task)
{
    (void)task;
    return kui_post(data, A15_TASK_POST, 0);
}

static void a15_go_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct a15_seen *s = state;
    if (m->msg == A15_GO) {
        CHECK(kui_timer_start(app, A15_TIMER, 10, false) > 0, "F11: timer");
        CHECK(kui_post(app, A15_POST, 0) == 0, "F11: post");
        CHECK(kui_task_start(app, A15_TASK_DONE, a15_poster, app) > 0, "F11: task");
        return;
    }
    if (m->msg < 8) {
        s->source[m->msg] = m->source;
        s->agent[m->msg] = m->agent;
        s->got[m->msg]++;
    }
}

static void a15_go(enum kui_source source, uint32_t agent)
{
    static struct a15_seen seen;
    memset(&seen, 0, sizeof seen);
    struct kui_app_def def = { .size = sizeof def, .state = &seen, .view = a15_go_view,
                               .update = a15_go_update };
    CHECK(kui_app_create(&def, &a15_app) == 0, "F11: app");
    if (a15_app == NULL)
        return;
    kui_app_frame(a15_app, 200, 80);
    kui_id go = find_by_name(kui_app_ui(a15_app), "button", "Go");
    CHECK(kui_act(kui_app_ui(a15_app), go, KUI_ACT_PRESS, source, agent) == 0, "F11: press");
    uint64_t now = 1000;
    kui_app_tick(a15_app, now);
    for (int i = 0; i < 100000 && (!seen.got[A15_TIMER] || !seen.got[A15_TASK_POST] ||
                                   !seen.got[A15_TASK_DONE]); i++) {
        now += 1;
        kui_app_tick(a15_app, now);
        sched_yield();
    }
    uint32_t want = source == KUI_SOURCE_AGENT ? KUI_SOURCE_AGENT : KUI_SOURCE_PROGRAM;
    uint32_t want_agent = source == KUI_SOURCE_AGENT ? agent : 0;
    for (int k = A15_TIMER; k <= A15_TASK_DONE; k++)
        CHECK(seen.got[k] == 1 && seen.source[k] == want && seen.agent[k] == want_agent,
              "F11: message %d after a press by source %u: got %d, source %u agent %u", k,
              (unsigned)source, seen.got[k], seen.source[k], seen.agent[k]);
    kui_app_destroy(a15_app);
    a15_app = NULL;
}

/* F4: the blink never makes a tooltip late. */
static void a15_blink_and_tip(void)
{
    kui_ui *ui = new_ui();
    kui_begin(ui, 300, 120);
    kui_column(ui, KUI_KEY("root")) {
        kui_field(ui, "text", KUI_KEY("f"), .name = "F", .msg = 1);
        kui_button(ui, "Tip", KUI_KEY("b"), .tooltip = "A tip", .msg = 2);
    }
    CHECK(kui_end(ui) == 0, "F4: frame");
    kui_id f = find_by_name(ui, "textbox", "F"), b = find_by_name(ui, "button", "Tip");
    kui_act(ui, f, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    kui_tick(ui, 1000);                 /* the blink starts */
    struct gfx_rect r = rect_of(ui, b);
    struct kui_event mv = { .size = sizeof mv, .kind = KUI_EV_POINTER_MOVE, .x = r.x + 3,
                            .y = r.y + 3, .time_ms = 1100 };
    kui_event(ui, &mv);
    for (uint64_t t = 1110; t < 1600; t += 37) {
        uint32_t wait = kui_tick(ui, t);
        CHECK(wait <= 1600 - t, "F4: at %llu the tip is due in %llu ms, the tick waits %u",
              (unsigned long long)t, (unsigned long long)(1600 - t), wait);
    }
    kui_destroy(ui);
}

/* F5: a blink or a spinner's turn damages only the caret's box or the
 * spinner - painting the damage still equals painting everything. */
static void a15_tick_damage(void)
{
    kui_ui *ui = new_ui();
    struct canvas inc;
    canvas_init(&inc, 400, 300);
    for (int round = 0; round < 2; round++) {
        kui_begin(ui, 400, 300);
        kui_column(ui, KUI_KEY("root"), .gap = 4) {
            kui_field(ui, "blinking", KUI_KEY("f"), .name = "F", .msg = 1);
            for (int i = 0; i < 40; i++)
                kui_text(ui, "a text that stays", KUI_KEY_N("t", (uint64_t)i));
            kui_spinner(ui, KUI_KEY("s"));
        }
        CHECK(kui_end(ui) == 0, "F5: frame");
    }
    kui_id f = find_by_name(ui, "textbox", "F");
    kui_act(ui, f, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    kui_paint(ui, &inc.s, true);
    struct gfx_rect box = rect_of(ui, f);
    struct gfx_rect spin = rect_of(ui, kui_child_id(kui_child_id(root_id(), kui_key("root")),
                                                    kui_key("s")));
    for (uint64_t t = 2000; t < 4200; t += 265) {
        kui__test_looks = 0;
        kui_tick(ui, t);
        /* the editor and the spinner's parts, not the 40 texts */
        CHECK(kui__test_looks < 12, "F5: a tick found %llu looks",
              (unsigned long long)kui__test_looks);
        const struct gfx_damage *d = kui_damage(ui);
        for (uint32_t k = 0; k < d->count; k++) {
            struct gfx_rect near_box = gfx_rect_inset(box, 8), near_spin = gfx_rect_inset(spin, 8);
            struct gfx_rect in_box = gfx_rect_intersect(d->rects[k], near_box);
            struct gfx_rect in_spin = gfx_rect_intersect(d->rects[k], near_spin);
            bool inside = memcmp(&in_box, &d->rects[k], sizeof in_box) == 0 ||
                          memcmp(&in_spin, &d->rects[k], sizeof in_spin) == 0;
            CHECK(inside, "F5: the tick at %llu damaged " RECT_FMT " (box " RECT_FMT
                  ", spinner " RECT_FMT ")", (unsigned long long)t, RECT_ARGS(d->rects[k]),
                  RECT_ARGS(box), RECT_ARGS(spin));
        }
        check_incremental(ui, &inc, "F5: the blink and the turn");
    }
    free(inc.pixels);
    kui_destroy(ui);
}

/* F6: painting many damaged spots passes over subtrees away from them -
 * and still paints what painting everything paints. */
static void a15_spots(void)
{
    kui_ui *ui = new_ui();
    struct canvas inc;
    canvas_init(&inc, 640, 400);
    static int counts[64];
    for (int round = 0; round < 6; round++) {
        kui_begin(ui, 640, 400);
        kui_column(ui, KUI_KEY("root"), .gap = 2) {
            for (int r = 0; r < 16; r++)
                kui_row(ui, KUI_KEY_N("row", (uint64_t)r), .gap = 4) {
                    for (int c = 0; c < 4; c++) {
                        char label[16];
                        snprintf(label, sizeof label, "n%d", counts[r * 4 + c]);
                        kui_text(ui, label, KUI_KEY_N("t", (uint64_t)c));
                    }
                }
        }
        CHECK(kui_end(ui) == 0, "F6: frame");
        if (round == 0) {
            kui_paint(ui, &inc.s, true);
        } else {
            uint64_t spots = kui_damage(ui)->count;
            kui__test_visits = 0;
            check_incremental(ui, &inc, "F6: spots");
            /* the damage's paint, then the whole one (one visit a node) */
            uint64_t damage_visits = kui__test_visits - ui->node_count;
            CHECK(spots < 2 || damage_visits * 2 < spots * ui->node_count,
                  "F6: %llu spots visited %llu nodes of %u", (unsigned long long)spots,
                  (unsigned long long)damage_visits, ui->node_count);
        }
        for (int k = 0; k < 64; k += 9 + round)
            counts[k]++;
        CHECK(round == 0 || ui->ink == KUI__INK_READY || kui_damage(ui)->count < 2,
              "F6: the ink was found for spots");
    }
    free(inc.pixels);
    kui_destroy(ui);
}

/* F7: an access key's '&' taken out leaves no stale byte behind the label. */
static void a15_access_label(void)
{
    char label[] = "&File";
    uint8_t k;
    uint32_t at;
    uint32_t n = kui__access(label, 5, &k, &at);
    CHECK(n == 4 && strlen(label) == 4 && strcmp(label, "File") == 0 && k == 'f' && at == 0,
          "F7: \"&File\" became \"%s\" (%u)", label, n);
    char both[] = "Save && &Quit";
    n = kui__access(both, (uint32_t)strlen(both), &k, &at);
    CHECK(strcmp(both, "Save & Quit") == 0 && n == 11 && k == 'q' && at == 7,
          "F7: \"%s\" key %c at %u", both, k, at);
}

/* F8: a limit lowered below the text: typing adds nothing. */
static void a15_lowered_limit(void)
{
    kui_ui *ui = new_ui();
    for (int round = 0; round < 2; round++) {
        kui_begin(ui, 300, 80);
        kui_field(ui, "0123456789", KUI_KEY("f"), .name = "F", .msg = 1,
                  .max_length = round == 0 ? 0 : 5);
        CHECK(kui_end(ui) == 0, "F8: frame");
    }
    kui_id id = find_by_name(ui, "textbox", "F");
    kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    key(ui, KUI_KEY_END, 0);
    type(ui, "x");
    int32_t i = kui__node_of(ui, id);
    const struct kui_edit *e = i != KUI_NONE ? kui__edit_of(ui, i) : NULL;
    CHECK(e != NULL && e->len <= 10 && memchr(e->text, 'x', e->len) == NULL,
          "F8: typed past a lowered limit: %u bytes", e != NULL ? e->len : 0);
    kui_destroy(ui);
}

/* F9: Ctrl+V's buffer is wiped before it is freed. */
static bool a15_paste_clean;
static int a15_paste_seen;

static void a15_paste_freed(const char *buffer, size_t size)
{
    a15_paste_seen++;
    for (size_t i = 0; i < size; i++)
        if (buffer[i] != 0)
            a15_paste_clean = false;
}

static void a15_paste_wipe(void)
{
    kui_ui *ui = new_ui();
    kui_begin(ui, 300, 80);
    kui_password(ui, "", KUI_KEY("p"), .name = "Key", .msg = 1);
    CHECK(kui_end(ui) == 0, "F9: frame");
    struct kui_clipboard cb = { .size = sizeof cb, .get = clip_get, .put = clip_put };
    kui_set_clipboard(ui, &cb);
    memcpy(clip, "s3cret-from-clipboard", 21);
    clip_len = 21;
    kui_id id = find_by_name(ui, "password", "Key");
    kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    a15_paste_clean = true;
    a15_paste_seen = 0;
    kui__test_paste_freed = a15_paste_freed;
    key(ui, 'v', KUI_MOD_CTRL);
    kui__test_paste_freed = NULL;
    CHECK(a15_paste_seen == 1 && a15_paste_clean, "F9: the paste buffer freed with bytes in it "
          "(seen %d)", a15_paste_seen);
    kui_destroy(ui);
}

/* F12: digits and the zoom keys as shortcuts: named, parsed, pressed. */
static void a15_digit_shortcuts(void)
{
    static const struct { uint32_t keys; const char *name; } names[] = {
        { KUI_SHORTCUT(KUI_MOD_CTRL, '1'), "Ctrl+1" },
        { KUI_SHORTCUT(KUI_MOD_CTRL, '0'), "Ctrl+0" },
        { KUI_SHORTCUT(KUI_MOD_CTRL, '+'), "Ctrl+Plus" },
        { KUI_SHORTCUT(KUI_MOD_CTRL, '-'), "Ctrl+Minus" },
        { KUI_SHORTCUT(KUI_MOD_CTRL, '='), "Ctrl+=" },
        { KUI_SHORTCUT(KUI_MOD_CTRL, ','), "Ctrl+," },
        { KUI_SHORTCUT(KUI_MOD_ALT | KUI_MOD_SHIFT, '9'), "Alt+Shift+9" },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char out[32];
        uint32_t back = 0;
        CHECK(kui_shortcut_name(names[i].keys, out, sizeof out) > 0 &&
              strcmp(out, names[i].name) == 0 &&
              kui_shortcut_parse(out, strlen(out), &back) && back == names[i].keys,
              "F12: shortcut %s", names[i].name);
    }
    uint32_t got;
    static const char *const bad[] = { "1", "Shift+1", "Plus", "Ctrl+12", "Ctrl+!", "Ctrl+." };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!kui_shortcut_parse(bad[i], strlen(bad[i]), &got), "F12: \"%s\" isn't keys",
              bad[i]);
    kui_ui *ui = new_ui();
    kui_begin(ui, 300, 80);
    kui_button(ui, "Zoom in", KUI_KEY("z"), .msg = 9, .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, '+'));
    kui_button(ui, "Tab 2", KUI_KEY("t"), .msg = 8, .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, '2'));
    CHECK(kui_end(ui) == 0, "F12: frame");
    struct kui_msg m;
    CHECK((key(ui, '+', KUI_MOD_CTRL) & KUI_MESSAGE) && kui_message(ui, &m) && m.msg == 9,
          "F12: Ctrl+Plus presses Zoom in");
    CHECK((key(ui, '2', KUI_MOD_CTRL) & KUI_MESSAGE) && kui_message(ui, &m) && m.msg == 8,
          "F12: Ctrl+2 presses Tab 2");
    kui_destroy(ui);
}

static void test_audit15(void)
{
    a15_password_name();
    a15_click();
    a15_undo_attribution();
    a15_late_messages();
    k1344_taken_text_stays();
    a15_go(KUI_SOURCE_AGENT, 6);
    a15_go(KUI_SOURCE_PERSON, 0);
    a15_blink_and_tip();
    a15_tick_damage();
    a15_spots();
    a15_access_label();
    a15_lowered_limit();
    a15_paste_wipe();
    a15_digit_shortcuts();
}

int main(int argc, char **argv)
{
    if (argc != 4 && !(argc == 6 && strcmp(argv[4], "--out") == 0)) {
        fprintf(stderr, "usage: kui_core_test FONTS.kfp DARK.theme LIGHT.theme [--out DIR]\n");
        return 2;
    }
    if (argc == 6)
        out_dir = argv[5];
    struct kui_theme dark, light;
    if (!kui_host_fonts(argv[1]) || !read_theme(argv[2], &dark) || !read_theme(argv[3], &light))
        return 2;
    CHECK(kui_version() == KUI_VERSION, "version");
    CHECK(kui_version_minor() == KUI_VERSION_MINOR, "minor version");
    test_spin_box_value();
    test_segment_template_owns_hairline();
    test_window_asks();
    test_keyboard_asks();
    test_begin_move();
    test_terminate();
    test_several_windows();
    test_search_needs();
    test_notepad_needs();
    test_line_clip();
    test_layout();
    test_ids();
    test_diff_and_input();
    test_actions();
    test_limits();
    test_password_wipe();
    test_meaning();
    test_golden(&dark, &light);
    test_contrast_goldens();
    test_controls(&dark, &light);
    test_widgets(&dark, &light);
    test_text(&dark, &light);
    test_lists(&dark, &light);
    test_shell(&dark, &light);
    test_layout_scene(&dark, &light);
    test_dates();
    test_control_width();
    test_choose_scene(&dark, &light);
    test_app();
    test_app_fairness();
    test_tasks();
    test_agents();
    test_agents_behind_layers();
    test_time();
    test_multi();
    test_tooltips();
    test_hover_menus();
    test_shortcuts();
    test_access_keys(&dark);
    test_tk4(&dark);
    test_track();
    test_list_gap();
    test_share_layout();
    test_share_input(&dark);
    test_share_paint(&dark);
    test_tool_button(&dark);
    test_bare_field(&dark, &light);
    test_style_refusals();
    test_focus_always(&dark);
    test_follow(&dark, &light);
    test_high_contrast(&dark);
    test_system_prefs();
    test_changed_parts();
    test_raw_keys();
    test_middle_and_modifiers();
    test_tell_size();
    test_asks_menu();
    test_all_buttons();
    test_scrollbar(&dark);
    test_container_bar(&dark);
    test_badge_round(&dark);
    test_arrows_out();
    test_drag_items();
    test_text_select();
    test_focus_soon();
    test_list_reveal();
    test_tile_gap_and_nav_detail();
    test_kovalen_look();
    test_kovalen_look_two_bars();
    test_audit15();
    if (failures == 0)
        printf("kui core: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
