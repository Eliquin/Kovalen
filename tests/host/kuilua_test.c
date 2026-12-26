/*
 * kuilua_test.c - host checks for Kovalen UI's Lua binding (TK6;
 * user/musl/kuilua), built with Lua 5.4.7 from its release tarball, kui,
 * -Wall -Wextra -Werror and ASan/UBSan (GNUmakefile, kuilua-host-test).
 *
 *   kuilua_test FONTS.kfp DARK.theme LIGHT.theme SAMPLE_FOLDER...
 *
 * The sample apps (apps/lua-*) pass their self-tests here as on Kovalen;
 * the Lua counter draws exactly the pixels of the C counter, with the
 * same meaning tree, in three states; and hostile scripts - syntax
 * errors, endless loops, memory bombs, bad properties, bytecode, a kept
 * ui, deep nesting, too many names, a state that can't be copied - each
 * end in a clear refusal or the failure page, never a crash (the
 * sanitizers watch).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "kui/kui.h"
#include "programs/kui_examples.h"
#include "musl/kuilua/kuilua.h"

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

static char *read_file(const char *path, size_t *length)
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
    if (buf != NULL) {
        buf[n] = '\0';
        *length = (size_t)n;
    }
    return buf;
}

static bool read_theme(const char *path, struct kui_theme *t)
{
    size_t n;
    char *text = read_file(path, &n);
    struct kui_theme_error e;
    bool ok = text != NULL && kui_theme_parse(text, n, NULL, t, &e) == 0;
    free(text);
    return ok;
}

static kuilua *load_text(const char *source, size_t memory, uint32_t call_ms, char *why,
                         size_t why_size, int *r)
{
    struct kuilua_options o = { .size = sizeof o, .source = source, .length = strlen(source),
                                .chunk = "test.lua", .memory = memory, .call_ms = call_ms };
    kuilua *k = NULL;
    *r = kuilua_load(&o, &k, why, why_size);
    return k;
}

/* Where the samples' named pictures go (--out DIR; NULL: nowhere). */
static const char *out_dir;

/* ------------------------------------------------------- the samples -- */

static void test_sample(const char *folder, const struct kui_theme *light)
{
    char path[512];
    snprintf(path, sizeof path, "%s/main.lua", folder);
    size_t n;
    char *src = read_file(path, &n);
    CHECK(src != NULL, "%s: can't read", path);
    if (src == NULL)
        return;
    struct kuilua_options o = { .size = sizeof o, .source = src, .length = n,
                                .chunk = "main.lua", .folder = folder };
    kuilua *k = NULL;
    char why[512];
    int r = kuilua_load(&o, &k, why, sizeof why);
    CHECK(r == 0, "%s: %s", path, why);
    if (r == 0) {
        /* in the app's own folder, as the runner runs an app (main.c) */
        char back[4096];
        bool moved = getcwd(back, sizeof back) != NULL && chdir(folder) == 0;
        CHECK(moved, "%s: can't enter its folder", folder);
        int failed = kuilua_selftest(k, light, out_dir);
        CHECK(failed == 0, "%s: its self-test: %d failed", path, failed);
        CHECK(!moved || chdir(back) == 0, "back from %s", folder);
        kuilua_free(k);
    }
    free(src);
}

/* The Lua counter against the C one: the same pixels and meaning. */
static void test_counter_pixels(const char *folder, const struct kui_theme *dark)
{
    char path[512];
    snprintf(path, sizeof path, "%s/main.lua", folder);
    size_t n;
    char *src = read_file(path, &n);
    if (src == NULL)
        return;
    struct kuilua_options o = { .size = sizeof o, .source = src, .length = n, .chunk = "main.lua" };
    kuilua *k = NULL;
    char why[256];
    CHECK(kuilua_load(&o, &k, why, sizeof why) == 0, "the Lua counter: %s", why);
    free(src);
    if (k == NULL)
        return;
    struct kui_app_def def;
    kuilua_app_def(k, &def);
    def.theme = dark;
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "the Lua counter starts");
    struct counter c = { 0 };
    kui_ui *cu = NULL;
    CHECK(kui_create(NULL, &cu) == 0, "a ui");
    kui_set_theme(cu, dark);
    kui_ui *lu = kui_app_ui(app);
    uint32_t *a = calloc(400 * 300, 4), *b = calloc(400 * 300, 4);
    for (int round = 0; round < 3 && a != NULL && b != NULL && app != NULL; round++) {
        if (round > 0) {                    /* 7 more, by pressing Add one in Lua */
            for (int i = 0; i < 7; i++) {
                kui_act(lu, EXAMPLE_ID("counter", "buttons", "add"), KUI_ACT_PRESS,
                        KUI_SOURCE_PERSON, 0);
                kui_app_event(app, &(struct kui_event){ .size = sizeof(struct kui_event) });
                kui_app_frame(app, 400, 300);
            }
            c.count += 7;
        }
        kui_app_frame(app, 400, 300);
        kui_begin(cu, 400, 300);
        counter_view(cu, &c, NULL);
        CHECK(kui_end(cu) == 0, "the C counter");
        struct gfx_surface sa, sb;
        memset(a, 0, 400 * 300 * 4);
        memset(b, 0, 400 * 300 * 4);
        gfx_surface_init(&sa, a, 400, 300, 400);
        gfx_surface_init(&sb, b, 400, 300, 400);
        kui_paint(cu, &sa, true);
        kui_paint(lu, &sb, true);
        CHECK(memcmp(a, b, 400 * 300 * 4) == 0,
              "round %d: the Lua counter draws other pixels than the C one", round);
        char ma[4096], mb[4096];
        kui_meaning(cu, ma, sizeof ma);
        kui_meaning(lu, mb, sizeof mb);
        CHECK(strcmp(ma, mb) == 0, "round %d: meaning trees differ:\n%s\n---\n%s", round, ma, mb);
    }
    free(a);
    free(b);
    kui_destroy(cu);
    kui_app_destroy(app);
    kuilua_free(k);
}

/* --------------------------------------------------- hostile scripts -- */

/* A script that loads, then fails while it runs: the failure page is
 * drawn, its reason has `expect`, and its Quit quits. */
static void runs_and_fails(const char *name, const char *source, const char *expect,
                           size_t memory, uint32_t call_ms)
{
    char why[512];
    int r;
    kuilua *k = load_text(source, memory, call_ms, why, sizeof why, &r);
    CHECK(r == 0, "%s: should load (%s)", name, why);
    if (k == NULL)
        return;
    struct kui_app_def def;
    kuilua_app_def(k, &def);
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "%s: starts", name);
    if (app == NULL) {
        kuilua_free(k);
        return;
    }
    kui_ui *ui = kui_app_ui(app);
    kui_app_frame(app, 400, 300);
    /* poke it: a press of whatever it has, then frames */
    kui_act(ui, EXAMPLE_ID("b"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
    kui_app_event(app, &(struct kui_event){ .size = sizeof(struct kui_event) });
    kui_app_frame(app, 400, 300);
    kui_app_tick(app, 5000);
    kui_app_frame(app, 400, 300);
    const char *f = kuilua_failure(k);
    CHECK(f != NULL && strstr(f, expect) != NULL, "%s: failure \"%s\", wanted \"%s\"", name,
          f != NULL ? f : "(none)", expect);
    char m[2048];
    kui_meaning(ui, m, sizeof m);
    CHECK(strstr(m, "This app stopped working") != NULL, "%s: the failure page:\n%s", name, m);
    CHECK(kui_act(ui, EXAMPLE_ID("kuilua-failure", "quit"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0)
          == 0, "%s: its Quit", name);
    kui_app_event(app, &(struct kui_event){ .size = sizeof(struct kui_event) });
    int code = 0;
    CHECK(kui_app_done(app, &code) && code == 1, "%s: Quit quits with 1", name);
    kui_app_destroy(app);
    kuilua_free(k);
}

static void refused(const char *name, const char *source, const char *expect)
{
    char why[512];
    int r;
    kuilua *k = load_text(source, 0, 500, why, sizeof why, &r);
    CHECK(r == -EINVAL && k == NULL && strstr(why, expect) != NULL,
          "%s: load gave %d \"%s\", wanted -EINVAL \"%s\"", name, r, why, expect);
    kuilua_free(k);
}

#define VIEW(body) "local app = {} function app.view(ui, s) " body " end return app"

/* TK9: content_colors passes through Lua (content-colors, the 65th
 * property): under high contrast the marked box keeps its red, the other
 * gives way to the window; a separator has none to keep. */
static void test_content_colors(void)
{
    char why[512];
    int r;
    kuilua *k = load_text(VIEW("ui:row({ key = 'r' }, function() "
                               "ui:box({ key = 'kept', width = 20, height = 10, "
                               "background = '#FFFF0000', content_colors = true }) "
                               "ui:box({ key = 'gone', width = 20, height = 10, "
                               "background = '#FFFF0000' }) end)"),
                          0, 500, why, sizeof why, &r);
    CHECK(r == 0 && k != NULL, "content_colors: loads (%s)", why);
    if (k == NULL)
        return;
    struct kui_app_def def;
    kuilua_app_def(k, &def);
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "content_colors: starts");
    if (app != NULL) {
        struct kui_choices c = *kui_get_choices(NULL);
        c.high_contrast = true;
        CHECK(kui_app_follow(app, &c, NULL) > 0, "high contrast followed");
        CHECK(kui_app_frame(app, 60, 20) == 0 && kuilua_failure(k) == NULL,
              "content_colors: drawn (%s)", kuilua_failure(k) ? kuilua_failure(k) : "");
        static uint32_t px[60 * 20];
        struct gfx_surface sf;
        gfx_surface_init(&sf, px, 60, 20, 60);
        kui_paint(kui_app_ui(app), &sf, true);
        uint32_t window = kui_get_theme(kui_app_ui(app))->color[KUI_C_WINDOW] & 0xFFFFFFu;
        CHECK((px[5 * 60 + 10] & 0xFFFFFFu) == 0xFF0000u && (px[5 * 60 + 30] & 0xFFFFFFu) == window,
              "content_colors kept the red (%06x), the other gave way (%06x)",
              px[5 * 60 + 10] & 0xFFFFFFu, px[5 * 60 + 30] & 0xFFFFFFu);
        kui_app_destroy(app);
    }
    kuilua_free(k);
    runs_and_fails("content_colors on a separator",
                   VIEW("ui:separator({ content_colors = true })"), "no property", 0, 500);
    /* K683: wheel_passes is wheel-passes, offered only with track (no
     * script makes a tracked element yet), so a box refuses it by name */
    runs_and_fails("wheel_passes on a box",
                   VIEW("ui:box({ wheel_passes = true })"), "no property \"wheel-passes\"",
                   0, 500);
}

static void test_hostile(void)
{
    refused("syntax", "local x = = 1", "unexpected symbol");
    refused("not a table", "return 42", "must return its app table");
    refused("no view", "return {}", "no view function");
    refused("view not a function", "return { view = 1 }", "no view function");
    refused("update not a function", "return { view = function() end, update = 2 }",
            "app.update must be a function");
    refused("bad size", "return { view = function() end, width = 99999 }", "0 to 4096");
    refused("endless top level", "while true do end", "took longer");
    refused("bytecode chunk", "\x1bLua", "attempt to load a binary chunk");
    {
        char why[128];
        int r;
        char *big = malloc(KUILUA_SCRIPT_MAX + 2);
        if (big != NULL) {
            memset(big, ' ', KUILUA_SCRIPT_MAX + 1);
            big[KUILUA_SCRIPT_MAX + 1] = '\0';
            struct kuilua_options o = { .size = sizeof o, .source = big,
                                        .length = KUILUA_SCRIPT_MAX + 1 };
            kuilua *k = NULL;
            r = kuilua_load(&o, &k, why, sizeof why);
            CHECK(r == -E2BIG && k == NULL, "a script over the limit: %d", r);
            free(big);
        }
        CHECK(kuilua_load(NULL, NULL, why, sizeof why) == -EINVAL, "no options");
    }
    runs_and_fails("error in view", VIEW("error('boom')"), "boom", 0, 500);
    runs_and_fails("error object", VIEW("error({})"), "table", 0, 500);
    runs_and_fails("endless view", VIEW("while true do end"), "took longer", 0, 300);
    runs_and_fails("memory bomb", VIEW("local t = {} for i = 1, 1e9 do t[i] = ('x'):rep(1000) .. i end"),
                   "not enough memory", 8u << 20, 5000);
    runs_and_fails("no such element", VIEW("ui:nosuch({})"), "attempt to call", 0, 500);
    runs_and_fails("by name", VIEW("ui:element('nosuch', {})"), "no such element", 0, 500);
    runs_and_fails("bad value", VIEW("ui:column({ gap = 'lots' })"), "a whole number", 0, 500);
    runs_and_fails("bad word", VIEW("ui:button('x', { variant = 'loud' })"), "one of", 0, 500);
    runs_and_fails("unknown property", VIEW("ui:button('x', { colour = 'red' })"),
                   "no property", 0, 500);
    /* K532: cursor is a property Lua knows (its shapes are checked) */
    runs_and_fails("bad cursor", VIEW("ui:button('x', { cursor = 'sideways' })"), "one of", 0,
                   500);
    runs_and_fails("fraction", VIEW("ui:column({ gap = 1.5 })"), "whole number", 0, 500);
    runs_and_fails("msg number", VIEW("ui:button('x', { msg = 3 })"), "message's name", 0, 500);
    runs_and_fails("children of a leaf", VIEW("ui:button('x', {}, function() end)"),
                   "holds no children", 0, 500);
    runs_and_fails("zero byte", VIEW("ui:text('a\\0b')"), "zero byte", 0, 500);
    runs_and_fails("function value", VIEW("ui:column({ gap = print })"), "not function", 0, 500);
    runs_and_fails("bad pad", VIEW("ui:column({ pad = { 1, 2, 3 } })"), "1, 2 or 4", 0, 500);
    runs_and_fails("image", VIEW("ui:image({})"), "program's own code", 0, 500);
    runs_and_fails("deep nesting", VIEW("local function d(n) ui:column({}, function() d(n + 1) end) end d(0)"),
                   "open", 0, 2000);
    runs_and_fails("error inside children", VIEW("ui:column({}, function() ui:row({}, function() error('deep') end) end)"),
                   "deep", 0, 500);
    runs_and_fails("bytecode via load",
                   VIEW("local f = load(string.dump(function() end)) if not f then error('refused bytecode') end"),
                   "refused bytecode", 0, 500);
    runs_and_fails("yield across", VIEW("coroutine.wrap(function() ui:column({}, function() coroutine.yield() end) end)()"),
                   "yield", 0, 500);
    runs_and_fails("missing module", VIEW("require('nothere')"), "nothere", 0, 500);
    runs_and_fails("module path", VIEW("require('../etc/x')"), "letters, digits", 0, 500);
    runs_and_fails("names", VIEW("for i = 1, 1100 do ui:button('x', { key = 'b' .. i, msg = 'm' .. i }) end"),
                   "message names", 0, 2000);
    runs_and_fails("list item key",
                   VIEW("ui:list({ count = 2, height = 100 }, function(i) ui:item({ key = 'k' }) end)"),
                   "its place", 0, 500);
    runs_and_fails("two items a place",
                   VIEW("ui:list({ count = 2, height = 100 }, function(i) ui:item({}) ui:item({}) end)"),
                   "one <item>", 0, 500);
    runs_and_fails("list msg shared",
                   VIEW("ui:button('x', { key = 'b', msg = 'pick' }) ui:list({ count = 1, height = 50, msg = 'pick' })"),
                   "its own", 0, 500);
    /* a kept ui, used from update; a ctl used from view */
    runs_and_fails("kept ui",
                   "local kept local app = {} function app.view(ui, s) kept = ui "
                   "ui:button('b', { key = 'b', msg = 'go' }) end "
                   "function app.update(s, m) kept:text('late') end return app",
                   "only there while view", 0, 500);
    runs_and_fails("update error",
                   "local app = {} function app.view(ui, s) ui:button('b', { key = 'b', msg = 'go' }) end "
                   "function app.update(s, m) error('in update') end return app",
                   "in update", 0, 500);
    runs_and_fails("init error", "return { view = function() end, init = function() error('in init') end }",
                   "in init", 0, 500);
    runs_and_fails("undo with a function",
                   "return { undo = true, view = function() end, init = function() return { f = print } end }",
                   "plain data", 0, 500);
    runs_and_fails("undo with a cycle",
                   "return { undo = true, view = function() end, "
                   "init = function() local t = {} t.me = t return t end }",
                   "a table twice", 0, 500);
    runs_and_fails("undoable without undo",
                   "local app = {} function app.view(ui, s) ui:button('b', { key = 'b', msg = 'go' }) end "
                   "function app.update(s, m, ctl) ctl:undoable() end return app",
                   "app.undo = true", 0, 500);
    runs_and_fails("bad timer",
                   "return { view = function() end, init = function(ctl) ctl:timer(0, 't') end }",
                   "1 ms to a day", 0, 500);
}

/* ---------------------------------------------------- app.styles -- */

/* K489: app.styles brings a layout file's classes and templates; the
 * view names them, and they change what is drawn. Bad files, names and
 * a template the file lacks are refused with the reason. */
static const char styles_file[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<kui-layout version=\"1\">\n"
    "  <class name=\"loud\">\n"
    "    <set background=\"danger\" color=\"on-accent\"/>\n"
    "  </class>\n"
    "  <template name=\"pill\">\n"
    "    <stack width=\"80\" height=\"30\" align-x=\"center\" align-y=\"center\" radius=\"15\" "
    "background=\"accent\"><text source=\"label\"/></stack>\n"
    "  </template>\n"
    "</kui-layout>\n";

static const char styled_app[] =
    "local app = { styles = 'look.xml' }\n"
    "function app.init() return { styled = false } end\n"
    "function app.view(ui, s)\n"
    "  ui:column({ key = 'c', width = '*', height = '*', pad = 12, gap = 8 }, function()\n"
    "    ui:button('Go', { key = 'go', msg = 'go', template = s.styled and 'pill' or nil })\n"
    "    ui:button('Loud', { key = 'l', msg = 'go', classes = s.styled and 'loud' or nil })\n"
    "    ui:button('Style', { key = 'b', msg = 'style' })\n"
    "  end)\n"
    "end\n"
    "function app.update(s, m) if m.name == 'style' then s.styled = not s.styled end end\n"
    "function app.selftest(t)\n"
    "  t:frame(300, 160)\n"
    "  local plain = t:pixels(300, 160)\n"
    "  t:press('c/b')\n"
    "  t:frame(300, 160)\n"
    "  t:check(t:pixels(300, 160) ~= plain, 'the template and the class are drawn')\n"
    "  t:press('c/b')\n"
    "  t:frame(300, 160)\n"
    "  t:check(t:pixels(300, 160) == plain, 'and gone again')\n"
    "end\n"
    "return app\n";

static bool put_file(const char *dir, const char *name, const char *text)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (f == NULL)
        return false;
    bool ok = fwrite(text, 1, strlen(text), f) == strlen(text);
    return fclose(f) == 0 && ok;
}

static kuilua *load_in(const char *dir, const char *source, char *why, size_t why_size, int *r)
{
    struct kuilua_options o = { .size = sizeof o, .source = source, .length = strlen(source),
                                .chunk = "main.lua", .folder = dir };
    kuilua *k = NULL;
    *r = kuilua_load(&o, &k, why, why_size);
    return k;
}

static void styles_refused(const char *dir, const char *what, const char *source,
                           const char *expect)
{
    char why[512];
    int r;
    kuilua *k = load_in(dir, source, why, sizeof why, &r);
    CHECK(r == -EINVAL && k == NULL && strstr(why, expect) != NULL,
          "%s: %d, \"%s\", wanted \"%s\"", what, r, why, expect);
    kuilua_free(k);
}

static void test_styles(void)
{
    char dir[] = "/tmp/kuilua-styles-XXXXXX";
    if (mkdtemp(dir) == NULL) {
        CHECK(false, "a folder for the styles test: %s", strerror(errno));
        return;
    }
    CHECK(put_file(dir, "look.xml", styles_file), "look.xml written");
    CHECK(put_file(dir, "bad.xml", "<kui-layout version=\"1\">\n  <class/>\n</kui-layout>\n"),
          "bad.xml written");
    char why[512];
    int r;
    kuilua *k = load_in(dir, styled_app, why, sizeof why, &r);
    CHECK(r == 0, "the styled app loads: %s", why);
    if (k != NULL) {
        int failed = kuilua_selftest(k, NULL, NULL);
        CHECK(failed == 0 && kuilua_failure(k) == NULL, "the styled app's self-test: %d (%s)",
              failed, kuilua_failure(k) != NULL ? kuilua_failure(k) : "");
        kuilua_free(k);
    }
    styles_refused(dir, "a file that isn't there",
                   "return { styles = 'none.xml', view = function() end }", "none.xml");
    styles_refused(dir, "a bad file", "return { styles = 'bad.xml', view = function() end }",
                   "line 2");
    styles_refused(dir, "a path", "return { styles = '../look.xml', view = function() end }",
                   "NAME.xml");
    styles_refused(dir, "not .xml", "return { styles = 'look', view = function() end }",
                   "NAME.xml");
    styles_refused(dir, "not a text", "return { styles = 3, view = function() end }", "NAME.xml");
    styles_refused(NULL, "no folder", "return { styles = 'look.xml', view = function() end }",
                   "no folder");
    /* a template the file doesn't define, and one with no styles at all */
    k = load_in(dir, "return { styles = 'look.xml', view = function(ui) "
                     "ui:button('x', { key = 'b', template = 'nosuch' }) end }",
                why, sizeof why, &r);
    CHECK(r == 0, "loads: %s", why);
    if (k != NULL) {
        struct kui_app_def def;
        kuilua_app_def(k, &def);
        kui_app *app = NULL;
        CHECK(kui_app_create(&def, &app) == 0, "starts");
        if (app != NULL) {
            kui_app_frame(app, 300, 200);
            const char *f = kuilua_failure(k);
            CHECK(f != NULL && strstr(f, "no template of that name") != NULL, "nosuch: %s",
                  f != NULL ? f : "(none)");
            kui_app_destroy(app);
        }
        kuilua_free(k);
    }
    runs_and_fails("template without styles", VIEW("ui:button('x', { template = 'pill' })"),
                   "no template of that name", 0, 500);
    char path[600];
    snprintf(path, sizeof path, "%s/look.xml", dir);
    unlink(path);
    snprintf(path, sizeof path, "%s/bad.xml", dir);
    unlink(path);
    CHECK(rmdir(dir) == 0, "the styles folder removed");
}

/* A good script's undo, by generations, through many steps. */
static void test_undo(void)
{
    const char *src =
        "local app = { undo = true }\n"
        "function app.init() return { n = 0, log = {} } end\n"
        "function app.view(ui, s) ui:button('+', { key = 'b', msg = 'go' })\n"
        "  ui:button('t', { key = 'quiet', msg = 'quiet' }) end\n"
        "function app.update(s, m, ctl)\n"
        "  if m.name == 'go' then s.n = s.n + 1; s.log[#s.log + 1] = s.n; ctl:undoable()\n"
        "  else s.quiet = (s.quiet or 0) + 1 end end\n"
        "return app\n";
    char why[256];
    int r;
    kuilua *k = load_text(src, 0, 0, why, sizeof why, &r);
    CHECK(r == 0, "undo app: %s", why);
    if (k == NULL)
        return;
    struct kui_app_def def;
    kuilua_app_def(k, &def);
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "undo app starts");
    kui_ui *ui = kui_app_ui(app);
    struct kui_event none = { .size = sizeof none };
    kui_app_frame(app, 200, 100);
    for (int i = 0; i < 300; i++) {         /* past kui's 100 steps and a sweep */
        kui_act(ui, EXAMPLE_ID(i % 3 == 2 ? "quiet" : "b"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
        kui_app_event(app, &none);
        kui_app_frame(app, 200, 100);
    }
    CHECK(kuilua_failure(k) == NULL, "no failure: %s", kuilua_failure(k));
    int undone = 0;
    while (kui_undo(app) == 0) {
        kui_app_frame(app, 200, 100);
        undone++;
    }
    CHECK(undone == 100, "kui keeps 100 steps: %d", undone);
    CHECK(kuilua_failure(k) == NULL, "undo all the way: %s", kuilua_failure(k));
    int redone = 0;
    while (kui_redo(app) == 0) {
        kui_app_frame(app, 200, 100);
        redone++;
    }
    CHECK(redone == 100, "and redo them: %d", redone);
    CHECK(kuilua_failure(k) == NULL, "redo all the way: %s", kuilua_failure(k));
    kui_app_destroy(app);
    kuilua_free(k);
}

/* ---------------------------------------- the review's cases (TK6) -- */

/* A script's own self-test, run as the runner runs it: the failed count,
 * and the failure (or NULL). */
static int selftest_of(const char *src, size_t memory, uint32_t call_ms, char *failure,
                       size_t size)
{
    char why[512];
    int r;
    kuilua *k = load_text(src, memory, call_ms, why, sizeof why, &r);
    CHECK(r == 0, "loads: %s", why);
    if (k == NULL)
        return -1;
    int failed = kuilua_selftest(k, NULL, NULL);
    const char *f = kuilua_failure(k);
    snprintf(failure, size, "%s", f != NULL ? f : "");
    kuilua_free(k);
    return failed;
}

/* A script that must run (or fail cleanly) under its memory limit: no
 * abort, and if it failed, the failure page. */
static void survives(const char *name, const char *src, size_t memory)
{
    char why[512];
    int r;
    kuilua *k = load_text(src, memory, 5000, why, sizeof why, &r);
    if (k == NULL)                          /* refused at load: also clean */
        return;
    struct kui_app_def def;
    kuilua_app_def(k, &def);
    kui_app *app = NULL;
    CHECK(kui_app_create(&def, &app) == 0, "%s: starts", name);
    if (app != NULL) {
        kui_ui *ui = kui_app_ui(app);
        struct kui_event none = { .size = sizeof none };
        for (int i = 0; i < 4; i++) {
            kui_app_frame(app, 300, 200);
            kui_act(ui, EXAMPLE_ID("b"), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0);
            kui_app_event(app, &none);
        }
        kui_app_frame(app, 300, 200);
        if (kuilua_failure(k) != NULL) {
            char m[2048];
            kui_meaning(ui, m, sizeof m);
            CHECK(strstr(m, "This app stopped working") != NULL, "%s: the failure page:\n%s",
                  name, m);
        }
        kui_app_destroy(app);
    }
    kuilua_free(k);
}

/* What fills the heap to its last byte, in steps down to one. */
#define FILL "local head = false\n" \
    "local function grow(n) head = { head, string.rep('x', n) } end\n" \
    "local function fill() for _, n in ipairs({ 1000000, 100000, 10000, 1000, 100, 10, 1 }) do\n" \
    "  while pcall(grow, n) do end end while pcall(function() head = { head } end) do end end\n"

static void test_review(void)
{
    char failure[512];
    /* 1: a pad of four 20-digit numbers overran its text (stack overflow) */
    {
        const char *src = VIEW("local m = math.mininteger local p = {} "
                               "for i = 1, 60 do p['p' .. i] = { m, m, m, m } end ui:column(p)");
        survives("pad of long numbers", src, 0);
        runs_and_fails("pad of long numbers", src, "no property", 0, 500);
        char why[256];
        int r;
        kuilua *k = load_text(VIEW("ui:column({ key = 'c', pad = { math.mininteger, "
                                   "math.maxinteger, math.mininteger, math.maxinteger } })"),
                              0, 500, why, sizeof why, &r);
        if (k != NULL) {
            struct kui_app_def def;
            kuilua_app_def(k, &def);
            kui_app *app = NULL;
            kui_app_create(&def, &app);
            kui_app_frame(app, 200, 100);
            CHECK(kuilua_failure(k) != NULL, "a pad past kui's range is refused");
            kui_app_destroy(app);
            kuilua_free(k);
        }
    }
    /* 2: copying a state that nests deep needs Lua stack room (heap overflow) */
    for (int depth = 10; depth <= 70; depth += 20) {
        char src[512];
        snprintf(src, sizeof src,
                 "local app = { undo = true } function app.init() local r = {} local t = r "
                 "for i = 1, %d do t.a = {} t = t.a end return r end "
                 "function app.view(ui, s) ui:text('a', { key = 'a' }) end return app", depth);
        char why[256];
        int r;
        kuilua *k = load_text(src, 0, 2000, why, sizeof why, &r);
        if (k == NULL)
            continue;
        struct kui_app_def def;
        kuilua_app_def(k, &def);
        kui_app *app = NULL;
        kui_app_create(&def, &app);
        kui_app_frame(app, 200, 100);
        const char *f = kuilua_failure(k);
        if (depth < 64)
            CHECK(f == NULL, "a state %d deep is kept: %s", depth, f);
        else
            CHECK(f != NULL && strstr(f, "at most 64 deep") != NULL, "%d deep: %s", depth,
                  f != NULL ? f : "(none)");
        kui_app_destroy(app);
        kuilua_free(k);
    }
    /* 3: out of memory anywhere in the binding is a failure, not an abort */
    survives("full heap in init", "local app = {}\n" FILL
             "function app.init() fill() return { keep = head } end\n"
             "function app.view(ui, s) ui:text('a', { key = 'a' }) end return app", 4u << 20);
    survives("full heap in update", "local app = {}\n" FILL
             "function app.init() return { n = 0 } end\n"
             "function app.view(ui, s) ui:button('go', { key = 'b', msg = 'go' }) end\n"
             "function app.update(s, m) s.n = s.n + 1 if s.n == 2 then fill() end end return app",
             4u << 20);
    survives("full heap in view", "local app = {}\n" FILL
             "function app.init() return { n = 0 } end\n"
             "function app.view(ui, s) ui:button('go', { key = 'b', msg = 'go' })\n"
             "  if s.n >= 1 then fill() end end\n"
             "function app.update(s, m) s.n = s.n + 1 end return app", 4u << 20);
    survives("full heap with undo", "local app = { undo = true }\n" FILL
             "function app.init() return { n = 0 } end\n"
             "function app.view(ui, s) ui:button('go', { key = 'b', msg = 'go' }) end\n"
             "function app.update(s, m, ctl) s.n = s.n + 1 ctl:undoable() "
             "if s.n == 2 then fill() end end return app", 4u << 20);
    {
        int failed = selftest_of("local app = {}\n" FILL
                                 "function app.view(ui, s) ui:text('a', { key = 'a' }) end\n"
                                 "function app.selftest(t) fill() t:frame() t:pixels(64, 64) end\n"
                                 "return app", 4u << 20, 2000, failure, sizeof failure);
        CHECK(failed >= 0, "a full heap in the self-test fails cleanly");
    }
    /* 4: an error inside an element's children, caught by the script,
     * left the element open: kui_end refused the frame, with no page */
    {
        char why[256];
        int r;
        kuilua *k = load_text(VIEW("pcall(ui.row, ui, { key = 'a' }, function() error('x') end) "
                                   "pcall(ui.list, ui, { key = 'l', count = 3, height = 90 }, "
                                   "  function(i) ui:item({}) error('y') end) "
                                   "ui:text('hi', { key = 't' })"),
                              0, 500, why, sizeof why, &r);
        CHECK(k != NULL, "caught child error: loads: %s", why);
        if (k != NULL) {
            struct kui_app_def def;
            kuilua_app_def(k, &def);
            kui_app *app = NULL;
            kui_app_create(&def, &app);
            CHECK(kui_app_frame(app, 300, 200) == 0, "the frame ends well");
            CHECK(kuilua_failure(k) == NULL, "no failure: %s", kuilua_failure(k));
            char m[2048];
            kui_meaning(kui_app_ui(app), m, sizeof m);
            CHECK(strstr(m, "hi") != NULL, "the text after it is there:\n%s", m);
            kui_app_destroy(app);
            kuilua_free(k);
        }
    }
    /* 5: dead redo states took the places of live undo ones ("no longer
     * kept"): 100 steps, 200 rounds of a step and its undo, then undo all */
    {
        int failed = selftest_of(
            "local app = { undo = true } function app.init() return { n = 0 } end "
            "function app.view(ui, s) ui:button('go', { key = 'b', msg = 'go' }) end "
            "function app.update(s, m, ctl) s.n = s.n + 1 ctl:undoable() end "
            "function app.selftest(t) for i = 1, 100 do t:press('b') end "
            "  for i = 1, 200 do t:press('b') t:undo() end "
            "  t:check(t:state().n == 100, 'n after the rounds') "
            "  local undone = 0 while t:undo() do undone = undone + 1 end "
            "  t:check(undone == 99, 'every kept step undoes: ' .. undone) "
            "  t:check(t:state().n == 1, 'back to the oldest kept: ' .. t:state().n) "
            "  local redone = 0 while t:redo() do redone = redone + 1 end "
            "  t:check(redone == 100 and t:state().n == 101, 'and redoes, the last "
            "round too: ' .. redone) end return app",
            0, 5000, failure, sizeof failure);
        CHECK(failed == 0, "undo after many rounds: %d failed (%s)", failed, failure);
    }
    /* 6: a call inside the self-test (an update t:press caused) took the
     * self-test's time limit away, so an endless self-test never ended */
    {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        int failed = selftest_of(
            "local app = {} function app.view(ui, s) ui:button('go', { key = 'b', msg = 'go' }) end "
            "function app.update(s, m) end "
            "function app.selftest(t) t:press('b') t:frame() while true do end end return app",
            0, 100, failure, sizeof failure);
        clock_gettime(CLOCK_MONOTONIC, &b);
        double s = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
        CHECK(failed > 0 && strstr(failure, "took longer") != NULL,
              "an endless self-test stops: %d \"%s\"", failed, failure);
        CHECK(s < 10.0, "within its limit (1 s): %.1f s", s);
    }
    /* 7: a kept t re-entered kui from view and from update */
    {
        static const char *const reenter[] = {
            /* a press changes the state, so the view runs again, with T set */
            "local T local app = {} function app.init() return { n = 0 } end "
            "function app.view(ui, s) if T then T:frame(100, 100) end "
            "ui:button('a', { key = 'b', msg = 'm' }) end "
            "function app.update(s, m) s.n = s.n + 1 end "
            "function app.selftest(t) T = t t:press('b') end return app",
            "local T local app = {} function app.init() return { n = 0 } end "
            "function app.view(ui, s) ui:column({ key = 'c' }, function() "
            "if T then T:press('c/b') end ui:button('a' .. s.n, { key = 'b', msg = 'm' }) end) end "
            "function app.update(s, m) s.n = s.n + 1 end "
            "function app.selftest(t) T = t t:press('c/b') end return app",
            "local T local app = {} function app.view(ui, s) ui:button('a', { key = 'b', msg = 'm' }) end "
            "function app.update(s, m) if T then T:press('b') end end "
            "function app.selftest(t) T = t t:press('b') end return app",
            "local T local app = {} function app.init(ctl) if T then T:frame() end end "
            "function app.view(ui, s) end function app.selftest(t) T = t end return app",
        };
        for (size_t i = 0; i < sizeof reenter / sizeof reenter[0]; i++) {
            int failed = selftest_of(reenter[i], 0, 1000, failure, sizeof failure);
            if (i == 3)                     /* init ran before t existed: nothing to refuse */
                CHECK(failed == 0, "re-entry %zu: %d (%s)", i, failed, failure);
            else
                CHECK(failed > 0 && strstr(failure, "not from view, update or init") != NULL,
                      "re-entry %zu refused: %d \"%s\"", i, failed, failure);
        }
        /* a ctl kept from init is refused in view */
        runs_and_fails("kept ctl",
                       "local C local app = {} function app.init(ctl) C = ctl end "
                       "function app.view(ui, s) C:timer(10, 'x') end return app",
                       "only there in init and update", 0, 500);
    }
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: kuilua_test FONTS.kfp DARK.theme LIGHT.theme SAMPLE_FOLDER...\n");
        return 2;
    }
    static struct kui_theme dark, light;
    if (!kui_host_fonts(argv[1]) || !read_theme(argv[2], &dark) || !read_theme(argv[3], &light)) {
        fprintf(stderr, "kuilua_test: can't read the fonts or the themes\n");
        return 2;
    }
    if (argc >= 6 && strcmp(argv[argc - 2], "--out") == 0) {
        static char abs_out[4096];          /* the samples run in their folders */
        if (realpath(argv[argc - 1], abs_out) == NULL) {
            fprintf(stderr, "kuilua_test: no folder %s\n", argv[argc - 1]);
            return 2;
        }
        out_dir = abs_out;
        argc -= 2;
    }
    for (int i = 4; i < argc; i++)
        test_sample(argv[i], &light);
    for (int i = 4; i < argc; i++)
        if (strstr(argv[i], "lua-counter") != NULL)
            test_counter_pixels(argv[i], &dark);
    test_hostile();
    test_content_colors();
    test_undo();
    test_styles();
    test_review();
    if (failures != 0) {
        fprintf(stderr, "kui Lua binding: %d checks FAILED\n", failures);
        return 1;
    }
    printf("kui Lua binding: all checks passed (%d samples)\n", argc - 4);
    return 0;
}
