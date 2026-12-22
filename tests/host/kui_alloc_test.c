/*
 * kui_alloc_test.c - Kovalen UI when memory runs out (TK8s).
 *
 * Every allocation kui makes is made to fail in turn: the test runs a
 * scenario once with the 1st allocation refused, again with the 2nd, and
 * so on until a run makes fewer allocations than the one refused (nothing
 * left to refuse). malloc, calloc and realloc are wrapped at link time
 * (-Wl,--wrap=...), so kui's own calls are the ones refused.
 *
 * What each run must show:
 *   - no crash and no memory error (AddressSanitizer), no leak at exit
 *     (LeakSanitizer, which runs with it);
 *   - a refusal reported as an error (-ENOMEM from the call, or the
 *     frame's error from kui_end), never a half-made result reported as
 *     success;
 *   - and the ui left usable: with memory back, the same objects take the
 *     next frame, typing and clicks, and painting only the damage still
 *     equals painting everything (no stale damage or half-updated tree).
 *
 * Three scenarios: a ui (classes, a template, a frame of over 256
 * elements so the node array grows, text boxes and a password typed into,
 * the meaning tree, painting); a layout file (load, save, install, view);
 * and apps (the counter with undo, timers and posts; the to-do list's
 * self-test, which edits text and keeps undo states).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kui/kui.h"
#include "gfx/font.h"
#include "programs/kui_examples.h"

bool kui_host_fonts(const char *path);

static int failures;

#define CHECK(cond, ...) do {                                           \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

/* ------------------------------------------------ refusing allocations -- */

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *p, size_t size);

static bool armed;                      /* refusing at all                    */
static long made, refuse_at;            /* allocations so far; which to refuse */
static bool refused;                    /* this run refused one               */

static bool refuse_now(void)
{
    if (!armed)
        return false;
    if (made++ != refuse_at)
        return false;
    refused = true;
    return true;
}

void *__wrap_malloc(size_t size)
{
    return refuse_now() ? NULL : __real_malloc(size);
}

void *__wrap_calloc(size_t count, size_t size)
{
    return refuse_now() ? NULL : __real_calloc(count, size);
}

void *__wrap_realloc(void *p, size_t size)
{
    return refuse_now() ? NULL : __real_realloc(p, size);
}

static void arm(long at)
{
    made = 0;
    refuse_at = at;
    refused = false;
    armed = true;
}

static void disarm(void)
{
    armed = false;
}

/* Run a scenario with each allocation refused in turn; how many runs. */
static long every_refusal(const char *name, void (*scenario)(long at))
{
    long at = 0;
    for (; at < 100000; at++) {
        scenario(at);
        disarm();
        if (!refused)
            break;                      /* it made fewer than `at` allocations */
    }
    CHECK(at > 0 && at < 100000, "%s: %ld runs", name, at);
    if (getenv("KUI_ALLOC_VERBOSE") != NULL)
        printf("  %s: %ld allocations refused in turn\n", name, at);
    return at;
}

/* ----------------------------------------------------------- surfaces -- */

static struct kui_theme dark;

struct canvas {
    struct gfx_surface s;
    uint32_t *pixels;
};

static bool canvas_init(struct canvas *c, int32_t w, int32_t h)
{
    c->pixels = __real_calloc((size_t)w * (size_t)h, sizeof *c->pixels);
    return c->pixels != NULL && gfx_surface_init(&c->s, c->pixels, w, h, w);
}

/* Painting only the damage equals painting everything. */
static bool paints_alike(kui_ui *ui, struct canvas *inc)
{
    kui_paint(ui, &inc->s, false);
    struct canvas full;
    if (!canvas_init(&full, inc->s.width, inc->s.height))
        return false;
    kui_paint(ui, &full.s, true);
    bool same = memcmp(full.pixels, inc->pixels,
                       (size_t)inc->s.width * (size_t)inc->s.height * sizeof *inc->pixels) == 0;
    free(full.pixels);
    return same;
}

/* --------------------------------------------------------- a ui itself -- */

static const struct kui_setter loud[] = {
    KUI_SET(0, 0, KUI_PR_FONT, KUI_V_FONT, KUI_F_STRONG),
};
static const struct kui_setter round_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 12),
};
static const struct kui_part round_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .props = { .size = sizeof(struct kui_props) },
      .setters = round_face, .setter_count = 1 },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .props = { .size = sizeof(struct kui_props) } },
};
static const struct kui_template round_template = {
    .size = sizeof(struct kui_template), .name = "round", .parts = round_parts,
    .part_count = 2,
};

static long paste_get(void *user, char *buffer, size_t size)
{
    (void)user;
    static const char text[] = "pasted";
    size_t n = sizeof text - 1 < size ? sizeof text - 1 : size;
    memcpy(buffer, text, n);
    return (long)n;
}

static kui_id root_child(const char *key)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key(key));
}

static void ui_view(kui_ui *ui, bool loud_class, uint32_t round, int rows)
{
    kui_column(ui, KUI_KEY("all"), .gap = 2) {
        kui_text(ui, "Out of memory, on purpose", .classes = loud_class ? "loud" : NULL);
        kui_field(ui, "hello", KUI_KEY("f"), .msg = 1, .tooltip = "a text box");
        kui_password(ui, "secret", KUI_KEY("pw"), .msg = 2);
        kui_textarea(ui, "two\nlines", KUI_KEY("area"), .msg = 3);
        kui_button(ui, "Round", KUI_KEY("b"), .template_id = round, .msg = 4);
        kui_button(ui, "Own look", KUI_KEY("own"), .setters = loud, .setter_count = 1,
                   .msg = 5);           /* the frame's setter space grows */
        kui_column(ui, KUI_KEY("rows")) {
            for (int i = 0; i < rows; i++)
                kui_text(ui, "row", KUI_KEY_N("r", (uint64_t)i));
        }
    }
}

static void ui_scenario(long at)
{
    arm(at);
    kui_ui *ui = NULL;
    int r = kui_create(NULL, &ui);
    if (r != 0) {
        CHECK(r == -ENOMEM && ui == NULL, "kui_create: %d", r);
        return;
    }
    kui_set_theme(ui, &dark);
    struct kui_clipboard clip = { .size = sizeof clip, .get = paste_get };
    kui_set_clipboard(ui, &clip);
    uint32_t round = 0;
    r = kui_class_add(ui, "loud", loud, 1);
    CHECK(r == 0 || r == -ENOMEM, "kui_class_add: %d", r);
    bool has_loud = r == 0;             /* refused: not listed by the view */
    r = kui_template_add(ui, &round_template, &round);
    CHECK(r == 0 || r == -ENOMEM, "kui_template_add: %d", r);
    if (r != 0)
        round = 0;

    struct canvas inc;
    bool painted = false;
    disarm();                           /* the test's own canvas */
    bool canvas = canvas_init(&inc, 400, 500);
    armed = true;
    if (!canvas) {
        kui_destroy(ui);
        return;
    }
    kui_begin(ui, 400, 500);
    ui_view(ui, has_loud, round, 300);            /* over 256: the node array grows */
    r = kui_end(ui);
    CHECK(r == 0 || r == -ENOMEM, "the first frame: %d", r);
    kui_paint(ui, &inc.s, true);
    painted = true;
    kui_id f = kui_child_id(root_child("all"), kui_key("f"));
    kui_id pw = kui_child_id(root_child("all"), kui_key("pw"));
    kui_id area = kui_child_id(root_child("all"), kui_key("area"));
    static const char longer[] = " world, a longer line to make the buffer grow";
    r = kui_act_text(ui, f, longer, sizeof longer - 1, KUI_SOURCE_PERSON, 0);
    CHECK(r == 0 || r == -ENOMEM || r == -ENOENT, "typing: %d", r);
    kui_act_text(ui, area, "\nmore", 5, KUI_SOURCE_PERSON, 0);
    kui_act(ui, f, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    struct kui_event paste = { .size = sizeof paste, .kind = KUI_EV_KEY_DOWN, .key = 'v',
                               .modifiers = KUI_MOD_CTRL };
    kui_event(ui, &paste);
    kui_act(ui, pw, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    struct kui_event key = { .size = sizeof key, .kind = KUI_EV_TEXT, .text = "x",
                             .text_len = 1 };
    kui_event(ui, &key);
    char meaning[8192];
    kui_meaning(ui, meaning, sizeof meaning);
    struct kui_msg m;
    while (kui_message(ui, &m))
        ;
    kui_begin(ui, 400, 500);
    ui_view(ui, has_loud, round, 10);             /* most rows go */
    kui_end(ui);

    /* memory is back: the same ui must work */
    disarm();
    kui_begin(ui, 400, 500);
    ui_view(ui, has_loud, round, 300);
    r = kui_end(ui);
    CHECK(r == 0, "refusal %ld: the next frame with memory back: %d", at, r);
    r = kui_act_text(ui, f, "!", 1, KUI_SOURCE_PERSON, 0);
    CHECK(r == 0, "refusal %ld: typing with memory back: %d", at, r);
    while (kui_message(ui, &m))
        ;
    kui_begin(ui, 400, 500);
    ui_view(ui, has_loud, round, 300);
    CHECK(kui_end(ui) == 0, "refusal %ld: a frame after typing", at);
    CHECK(painted && paints_alike(ui, &inc),
          "refusal %ld: painting the damage differs from painting everything", at);
    kui_destroy(ui);
    free(inc.pixels);
}

/* ------------------------------------------------------- a layout file -- */

static const char layout_body[] =
    "<kui-layout version=\"1\">\n"
    "  <class name=\"loud\">\n"
    "    <set when=\"hot\" background=\"accent-hover\" font=\"strong\"/>\n"
    "  </class>\n"
    "  <template name=\"round\">\n"
    "    <stack radius=\"15\" background=\"accent\">\n"
    "      <text source=\"label\" color=\"on-accent\"/>\n"
    "    </stack>\n"
    "  </template>\n"
    "  <column key=\"all\" gap=\"4\">\n"
    "    <text classes=\"loud\">A layout file</text>\n"
    "    <field key=\"f\" msg=\"typed\">{name}</field>\n"
    "    <button key=\"b\" template=\"round\" msg=\"go\">Go</button>\n"
    "  </column>\n"
    "</kui-layout>\n";

static const struct kui_layout_msg layout_msgs[] = {
    { .name = "typed", .msg = 1 }, { .name = "go", .msg = 2 },
};

static const char *layout_text(void *user, const char *name)
{
    (void)user;
    return strcmp(name, "name") == 0 ? "Kovalen" : NULL;
}

static char *canonical;                 /* the file as saved with memory      */
static size_t canonical_length;

static void layout_scenario(long at)
{
    arm(at);
    kui_layout *l = NULL;
    struct kui_layout_error e;
    int r = kui_layout_load(layout_body, sizeof layout_body - 1, &l, &e);
    if (r != 0) {
        CHECK(r == -ENOMEM && l == NULL, "load: %d (%s)", r, e.message);
        return;
    }
    char *saved = NULL;
    size_t length = 0;
    r = kui_layout_save(l, &saved, &length);
    CHECK(r == 0 || (r == -ENOMEM && saved == NULL), "save: %d", r);
    free(saved);
    kui_ui *ui = NULL;
    if (kui_create(NULL, &ui) != 0) {
        kui_layout_free(l);
        return;
    }
    kui_set_theme(ui, &dark);
    int installed = kui_layout_install(ui, l);
    CHECK(installed == 0 || installed == -ENOMEM, "install: %d", installed);
    struct kui_layout_binding b = { .size = sizeof b, .msgs = layout_msgs, .msg_count = 2,
                                    .text = layout_text };
    kui_begin(ui, 300, 200);
    kui_layout_view(ui, l, &b);
    kui_end(ui);

    /* memory is back: the file saves as it reads, and installs (if it
     * didn't: all or nothing, K523) and shows */
    disarm();
    saved = NULL;
    r = kui_layout_save(l, &saved, &length);
    if (at < 0 && r == 0) {
        canonical = saved;              /* the run with memory to spare */
        canonical_length = length;
        saved = NULL;
    } else {
        CHECK(r == 0 && canonical != NULL && length == canonical_length &&
              memcmp(saved, canonical, length) == 0, "refusal %ld: the file saves as read", at);
    }
    free(saved);
    if (installed != 0)
        CHECK(kui_layout_install(ui, l) == 0, "refusal %ld: a refused install leaves room for "
              "another (all or nothing)", at);
    kui_begin(ui, 300, 200);
    r = kui_layout_view(ui, l, &b);
    CHECK(r == 0 && kui_end(ui) == 0, "refusal %ld: the view with memory back: %d", at, r);
    kui_destroy(ui);
    kui_layout_free(l);
}

/* ---------------------------------------------------------------- apps -- */

static void app_scenario(long at)
{
    arm(at);
    struct counter s = { 0 };
    struct kui_app_def def = { .size = sizeof def, .title = "Counter", .state = &s,
                               .state_size = sizeof s, .view = counter_view,
                               .update = counter_update };
    kui_app *app = NULL;
    int r = kui_app_create(&def, &app);
    if (r != 0) {
        CHECK(r == -ENOMEM && app == NULL, "kui_app_create: %d", r);
        return;
    }
    kui_ui *ui = kui_app_ui(app);
    kui_id add = EXAMPLE_ID("counter", "buttons", "add");
    struct kui_event none = { .size = sizeof none };
    for (int i = 0; i < 3; i++) {
        kui_app_frame(app, 400, 300);
        kui_act(ui, add, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        kui_app_event(app, &none);
    }
    kui_undo(app);
    kui_redo(app);
    kui_post(app, COUNTER_ADD, 0);
    kui_app_tick(app, 1000);

    /* memory is back: a click counts one, and undo takes it back */
    disarm();
    CHECK(kui_app_frame(app, 400, 300) == 0, "refusal %ld: a frame with memory back", at);
    int32_t before = s.count;
    CHECK(kui_act(ui, add, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0, "refusal %ld: click", at);
    kui_app_event(app, &none);
    CHECK(s.count == before + 1, "refusal %ld: a click counts one (%d after %d)", at,
          (int)s.count, (int)before);
    CHECK(kui_undo(app) == 0 && s.count == before, "refusal %ld: undo takes it back", at);
    kui_app_destroy(app);
}

static void todo_scenario(long at)
{
    arm(at);
    (void)todo_selftest();              /* refused: fails, cleanly */
    disarm();
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: kui_alloc_test FONTS.kfp DARK.theme\n");
        return 2;
    }
    if (!kui_host_fonts(argv[1]))
        return 2;
    FILE *f = fopen(argv[2], "rb");
    if (f == NULL) {
        perror(argv[2]);
        return 2;
    }
    static char text[KUI_THEME_FILE_MAX + 1];
    size_t n = fread(text, 1, sizeof text, f);
    fclose(f);
    struct kui_theme_error err;
    if (kui_theme_parse(text, n, NULL, &dark, &err) != 0) {
        fprintf(stderr, "%s: line %u: %s\n", argv[2], err.line, err.message);
        return 2;
    }
    /* each scenario passes with memory to spare first */
    ui_scenario(-1);
    layout_scenario(-1);
    app_scenario(-1);
    disarm();
    CHECK(todo_selftest() == 0, "the to-do list's self-test");
    long runs = every_refusal("ui", ui_scenario);
    runs += every_refusal("layout file", layout_scenario);
    runs += every_refusal("counter", app_scenario);
    runs += every_refusal("to-do list", todo_scenario);
    free(canonical);
    if (failures == 0)
        printf("kui out of memory: all checks passed (%ld allocations refused in turn)\n", runs);
    return failures == 0 ? 0 : 1;
}
