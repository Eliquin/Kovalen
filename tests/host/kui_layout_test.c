/*
 * kui_layout_test.c - host checks for Kovalen UI's element catalogue and
 * layout files (user/kui/catalog.c, xml.c, layoutfile.c; TK3b), built
 * with -Wall -Wextra -Werror and ASan/UBSan (GNUmakefile, kui-host-test).
 *
 *   kui_layout_test FONTS.kfp DARK.theme CATALOG.md
 *   kui_layout_test --catalog-doc OUT.md      (writes the documentation)
 *   kui_layout_test --seeds DIR               (writes the layout fuzzer's seeds)
 *
 * The catalogue: one entry per kind, with the traits style.c gives each
 * kind, the roles meaning.c gives, and as many words as each enum has;
 * docs/KUI_CATALOG.md is exactly what it generates. Layout files: the
 * counter's file is already canonical (save gives it back byte for byte)
 * and draws the very pixels the C view draws, with the same meaning tree;
 * every built-in template survives being saved and loaded, field for
 * field; a file using every element a file may hold loads, is described
 * without an error, and saves to a fixed point; bindings, messages,
 * slots, anchors, expanders, classes and templates work, and what is
 * missing is reported; and every kind of bad file is refused with its
 * line and a reason.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kui/kui.h"
#include "kui/internal.h"
#include "programs/kui_examples.h"

bool kui_host_fonts(const char *path);
/* internal, for comparing (kui/internal.h is the toolkit's own) */
const char *kui__role(uint8_t kind, uint8_t variant);
bool kui__is_control(uint8_t kind);
bool kui__takes_input(uint8_t kind);
bool kui__checkable(uint8_t kind);

static int failures;
static uint32_t templates_checked, refusals_checked;

#define CHECK(cond, ...) do {                                           \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

static kui_ui *new_ui(void)
{
    kui_ui *ui = NULL;
    if (kui_create(NULL, &ui) != 0)
        exit(2);
    return ui;
}

static char *read_file(const char *path, size_t *length)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *data = malloc((size_t)n + 1);
    if (data == NULL || fread(data, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(data);
        return NULL;
    }
    fclose(f);
    data[n] = '\0';
    *length = (size_t)n;
    return data;
}

static uint32_t words(const char *s)
{
    uint32_t n = 0;
    bool in = false;
    for (; s != NULL && *s != '\0'; s++) {
        if (*s != ' ' && !in)
            n++;
        in = *s != ' ';
    }
    return n;
}

/* ------------------------------------------------------ the catalogue -- */

/* docs/KUI_CATALOG.md, from the catalogue alone. */
static void catalog_doc(FILE *f)
{
    uint32_t pc, ec;
    const struct kui_cat_prop *props = kui_catalog_props(&pc);
    const struct kui_cat_hint *hints = kui_catalog_hints(NULL);
    const struct kui_cat_element *els = kui_catalog(&ec);
    fprintf(f, "# The Kovalen UI catalogue\n\n"
               "Every element a view can hold and every property it can be given, as the\n"
               "toolkit's catalogue (user/kui/catalog.c, `kui_catalog`) lists them. This file\n"
               "is generated from it (`make kui-catalog-doc`) and the host tests fail when the\n"
               "two differ, so it is always the toolkit's own word. What the catalogue is for:\n"
               "docs/TOOLKIT.md section 6c. Layout files: kui.h \"layout files\".\n\n"
               "## Properties\n\n"
               "A layout file writes each as an attribute; \"bindable\" ones may be\n"
               "`{name}`, the program's value each frame.\n\n"
               "| Property | Value | Default | Bindable | Section | What it is |\n"
               "|---|---|---|---|---|---|\n");
    for (uint32_t i = 0; i < pc; i++) {
        const struct kui_cat_prop *p = &props[i];
        char type[200];
        switch (p->type) {
        case KUI_CAT_INT:
            snprintf(type, sizeof type, "whole number, %lld to %lld", (long long)p->min,
                     (long long)p->max);
            break;
        case KUI_CAT_BOOL:   snprintf(type, sizeof type, "true or false"); break;
        case KUI_CAT_LENGTH: snprintf(type, sizeof type, "length"); break;
        case KUI_CAT_EDGES:  snprintf(type, sizeof type, "edges"); break;
        case KUI_CAT_COLOR:  snprintf(type, sizeof type, "colour"); break;
        case KUI_CAT_TEXT:   snprintf(type, sizeof type, "text"); break;
        case KUI_CAT_NAME:   snprintf(type, sizeof type, "name"); break;
        case KUI_CAT_SHORTCUT: snprintf(type, sizeof type, "keys (Ctrl+S, F5)"); break;
        case KUI_CAT_CHOICE:
            snprintf(type, sizeof type, "one of: %s",
                     p->choices != NULL ? p->choices : "the element's variants");
            break;
        case KUI_CAT_WORDS:  snprintf(type, sizeof type, "any of: %s", p->choices); break;
        default:             snprintf(type, sizeof type, "?"); break;
        }
        static const char *const groups[] = { "?", "identity", "content", "value", "behaviour",
                                              "layout", "look", "people and agents", "parts" };
        const struct kui_cat_hint *h = &hints[i];
        char how[160];
        snprintf(how, sizeof how, "%s%s%s%s%s", groups[h->group < 9 ? h->group : 0],
                 (h->flags & KUI_CAT_H_STATE) ? "; the person changes it" : "",
                 (h->flags & KUI_CAT_H_DATA) ? "; the program's data" : "",
                 (h->flags & KUI_CAT_H_DERIVED) ? "; left out: " : "",
                 (h->flags & KUI_CAT_H_DERIVED) ? h->derived : "");
        fprintf(f, "| `%s`%s | %s | %s | %s | %s | %s |\n", p->name,
                (p->flags & KUI_CAT_PART) ? " (template parts)" : "", type,
                p->fallback[0] != '\0' ? p->fallback : "-",
                (p->flags & KUI_CAT_BINDABLE) ? "yes" : "", how, p->summary);
    }
    fprintf(f, "\nLengths: `auto` (as big as the content), `*` or `N*` (a share of the room\n"
               "left), points, or a size token. Edges: `N`, `X,Y` or `L,T,R,B` points.\n"
               "Colours: a colour token, `#RRGGBB`, `#AARRGGBB` or `none`. Tokens:\n"
               "docs/DEFAULT_LOOK.md and user/kui/tokens.h.\n\n"
               "A template's `<set when=\"...\" unless=\"...\" PROPERTY=\"VALUE\"/>` changes a\n"
               "look by state (states: %s); it sets background, border, color (a token,\n"
               "`#AARRGGBB`, `none`, `alpha(token, 0-255)` or `mix(a, b, 0-255)`), radius\n"
               "(points or a size token), font, or visible.\n\n"
               "## Elements\n", kui_catalog_states());
    for (uint32_t i = 0; i < ec; i++) {
        const struct kui_cat_element *e = &els[i];
        fprintf(f, "\n### %s\n\n%c%s.\n\n", e->name, e->summary[0] >= 'a' && e->summary[0] <= 'z'
                ? e->summary[0] - 'a' + 'A' : e->summary[0], e->summary + 1);
        fprintf(f, "- Role in the meaning tree: `%s`\n", e->role);
        fprintf(f, "- Holds: %s\n", e->content == KUI_CAT_CHILDREN ? "elements"
                                  : e->content == KUI_CAT_LABEL ? "text (its label)" : "nothing");
        fprintf(f, "- In layout files: %s%s\n", (e->flags & KUI_CAT_IN_FILES) ? "yes" : "no",
                (e->flags & KUI_CAT_IS_PART) ? "; a template part" : "");
        if (e->flags & (KUI_CAT_CONTROL | KUI_CAT_INPUT))
            fprintf(f, "- %s%s%s\n", (e->flags & KUI_CAT_CONTROL) ? "A control (a template draws it)"
                                                                 : "Not a template's",
                    (e->flags & KUI_CAT_INPUT) ? "; takes input" : "",
                    (e->flags & KUI_CAT_CHECKABLE) ? "; can be checked" : "");
        if (e->variants != NULL)
            fprintf(f, "- Variants: %s\n", e->variants);
        uint32_t mn;
        const struct kui_cat_message *ms = kui_catalog_messages(e->name, &mn);
        static const char *const whats[] = { "PRESS", "ACTIVATE", "EXPAND", "COLLAPSE", "CLOSE",
            "TOGGLE", "RANGE", "RANGE_ADD", "ALL", "CURRENT", "KEY", "TEXT", "HOVER", "LEAVE",
            "DOWN", "DRAG", "UP", "WHEEL", "MENU", "CHOSEN", "SAVED", "TASK" };
        if (mn > 0)
            fprintf(f, "- Sends (its msg, with .what):\n");
        for (uint32_t k = 0; k < mn; k++) {
            fprintf(f, "  - `%s`: %s", ms[k].what < 22 ? whats[ms[k].what] : "?", ms[k].when);
            if (ms[k].value != NULL)
                fprintf(f, "; .value %s", ms[k].value);
            if (ms[k].text != NULL)
                fprintf(f, "; .text %s", ms[k].text);
            if (ms[k].last != NULL)
                fprintf(f, "; .last %s", ms[k].last);
            if (ms[k].xy != NULL)
                fprintf(f, "; .x, .y %s", ms[k].xy);
            fprintf(f, "\n");
        }
        if (e->states != 0) {
            fprintf(f, "- States:");
            const char *st = kui_catalog_states();
            uint32_t bit = 0;
            for (const char *p = st; *p != '\0'; bit++) {
                while (*p == ' ')
                    p++;
                const char *start = p;
                while (*p != '\0' && *p != ' ')
                    p++;
                if (e->states & (1u << bit))
                    fprintf(f, " %.*s", (int)(p - start), start);
            }
            fprintf(f, "\n");
        }
        fprintf(f, "- Properties:");
        bool first = true;
        for (uint32_t k = 0; k < pc; k++)
            if (kui_catalog_has(e, k)) {
                fprintf(f, "%s `%s`", first ? "" : ",", props[k].name);
                first = false;
            }
        fprintf(f, "%s\n", first ? " none" : "");
    }
}

static void test_catalogue(const char *doc_path)
{
    uint32_t pc, ec;
    const struct kui_cat_prop *props = kui_catalog_props(&pc);
    const struct kui_cat_element *els = kui_catalog(&ec);
    /* TK8a: a designer's hints - one per property, each with a section and
     * an editor that fits its type; derived ones say from what */
    uint32_t hc;
    const struct kui_cat_hint *hints = kui_catalog_hints(&hc);
    CHECK(hc == pc, "%u hints for %u properties", hc, pc);
    for (uint32_t i = 0; i < pc && i < hc; i++) {
        const struct kui_cat_hint *h = &hints[i];
        const struct kui_cat_prop *p = &props[i];
        CHECK(h->group >= KUI_CAT_G_IDENTITY && h->group <= KUI_CAT_G_PART &&
              h->editor >= KUI_CAT_ED_NUMBER && h->editor <= KUI_CAT_ED_ELEMENT,
              "%s: no section or editor", p->name);
        CHECK((h->group == KUI_CAT_G_PART) == ((p->flags & KUI_CAT_PART) != 0),
              "%s: the part section is for part-only properties", p->name);
        CHECK(((h->flags & KUI_CAT_H_DERIVED) != 0) == (h->derived != NULL),
              "%s: derived, and from what", p->name);
        bool fits;
        switch (p->type) {
        case KUI_CAT_INT:      fits = h->editor == KUI_CAT_ED_NUMBER; break;
        case KUI_CAT_BOOL:     fits = h->editor == KUI_CAT_ED_TOGGLE; break;
        case KUI_CAT_LENGTH:   fits = h->editor == KUI_CAT_ED_LENGTH; break;
        case KUI_CAT_EDGES:    fits = h->editor == KUI_CAT_ED_EDGES; break;
        case KUI_CAT_COLOR:    fits = h->editor == KUI_CAT_ED_COLOR; break;
        case KUI_CAT_CHOICE:   fits = h->editor == KUI_CAT_ED_CHOICE; break;
        case KUI_CAT_WORDS:    fits = h->editor == KUI_CAT_ED_WORDS; break;
        case KUI_CAT_SHORTCUT: fits = h->editor == KUI_CAT_ED_SHORTCUT; break;
        case KUI_CAT_TEXT:     fits = h->editor == KUI_CAT_ED_TEXT || h->editor == KUI_CAT_ED_CLASSES;
                               break;
        case KUI_CAT_NAME:     fits = h->editor == KUI_CAT_ED_NAME || h->editor == KUI_CAT_ED_MESSAGE ||
                                      h->editor == KUI_CAT_ED_TEMPLATE ||
                                      h->editor == KUI_CAT_ED_ELEMENT;
                               break;
        default:               fits = false; break;
        }
        CHECK(fits, "%s: editor %u doesn't fit type %u", p->name, h->editor, p->type);
    }
    /* every element's messages: grouped in the catalogue's order, a known
     * what, and present exactly for the elements that send something */
    uint32_t mc;
    const struct kui_cat_message *msgs = kui_catalog_messages(NULL, &mc);
    uint32_t at = 0;
    for (uint32_t i = 0; i < ec; i++) {
        uint32_t n;
        const struct kui_cat_message *mine = kui_catalog_messages(els[i].name, &n);
        CHECK((els[i].message != NULL) == (n > 0), "%s: %s, but %u messages listed", els[i].name,
              els[i].message != NULL ? els[i].message : "sends nothing", n);
        if (n == 0)
            continue;
        CHECK(mine == &msgs[at], "%s's messages out of the catalogue's order", els[i].name);
        for (uint32_t k = 0; k < n; k++) {
            CHECK(mine[k].what <= KUI_WHAT_TASK && mine[k].when != NULL,
                  "%s: a message without a known what or a when", els[i].name);
            for (uint32_t j = 0; j < k; j++)
                CHECK(mine[j].what != mine[k].what, "%s: what %u twice", els[i].name,
                      mine[k].what);
        }
        at = (uint32_t)(mine - msgs) + n;
    }
    CHECK(at == mc, "%u messages belong to no element", mc - at);
    CHECK(kui_catalog_messages("nosuch", &mc) == NULL && mc == 0, "no such element");
    CHECK(pc <= 128, "%u properties: more than kui's two-word sets hold", pc);
    for (uint32_t i = 0; i < pc; i++) {
        CHECK(props[i].name != NULL && props[i].summary != NULL && props[i].fallback != NULL,
              "property %u is incomplete", i);
        for (uint32_t j = 0; j < i; j++)
            CHECK(strcmp(props[i].name, props[j].name) != 0, "property %s twice", props[i].name);
        CHECK(props[i].type != KUI_CAT_INT || props[i].min <= props[i].max, "%s's range",
              props[i].name);
    }
    /* one entry per kind, agreeing with the code */
    for (uint32_t kind = 1; kind < KUI_KIND_COUNT; kind++) {
        uint32_t found = 0;
        for (uint32_t i = 0; i < ec; i++) {
            if (els[i].kind != kind)
                continue;
            found++;
            const struct kui_cat_element *e = &els[i];
            CHECK(!!(e->flags & KUI_CAT_CONTROL) == kui__is_control((uint8_t)kind),
                  "%s: control", e->name);
            CHECK(!!(e->flags & KUI_CAT_INPUT) == kui__takes_input((uint8_t)kind),
                  "%s: input", e->name);
            CHECK(!!(e->flags & KUI_CAT_CHECKABLE) == kui__checkable((uint8_t)kind),
                  "%s: checkable", e->name);
            CHECK(strcmp(e->role, kui__role((uint8_t)kind, 0)) == 0, "%s: role %s, not %s",
                  e->name, e->role, kui__role((uint8_t)kind, 0));
            CHECK(((e->flags & KUI_CAT_IS_PART) != 0) ==
                  (kind == KUI_ROW || kind == KUI_COLUMN || kind == KUI_STACK ||
                   kind == KUI_GRID || kind == KUI_TEXT || kind == KUI_BOX ||
                   kind == KUI_MARK || kind == KUI_IMAGE || kind == KUI_EDITOR),
                  "%s: a template part or not, as kui_template_add says", e->name);
        }
        CHECK(found == 1, "kind %u has %u catalogue entries", kind, found);
    }
    for (uint32_t i = 0; i < ec; i++) {
        const struct kui_cat_element *e = &els[i];
        CHECK(kui_catalog_find(e->name) == e, "%s twice, or not found", e->name);
        CHECK(pc >= 64 || (e->props >> pc) == 0, "%s: a property past the list", e->name);
        CHECK(e->variants == NULL || (e->props & (1ull << 4)), "%s: variants without variant",
              e->name);
        CHECK(e->summary != NULL && e->role != NULL, "%s is incomplete", e->name);
    }
    CHECK(kui_catalog_find("nothing") == NULL && kui_catalog_find(NULL) == NULL, "find");
    /* as many words as each enum has values */
    static const struct { const char *element; uint32_t count; } variants[] = {
        { "button", KUI_BUTTON_TOOL + 1 }, { "layer", KUI_LAYER_TOAST + 1 },
        { "menu-item", KUI_MENU_ITEM_CHOICE + 1 }, { "disclosure", KUI_DISCLOSURE_HEADER + 1 },
        { "splitter", KUI_SPLIT_ROWS + 1 }, { "crumb", KUI_CRUMB_EDIT + 1 },
        { "tab", KUI_TAB_PAGE + 1 }, { "list", KUI_LIST_TILES + 1 },
        { "spinbox", KUI_SPIN_TIME + 1 }, { "field", KUI_FIELD_SEARCH + 1 },
        { "badge", KUI_BADGE_QUESTION + 1 }, { "header", 2 },
        { "share", KUI_SHARE_FREE + 1 },
    };
    for (size_t i = 0; i < sizeof variants / sizeof variants[0]; i++) {
        const struct kui_cat_element *e = kui_catalog_find(variants[i].element);
        CHECK(e != NULL && words(e->variants) == variants[i].count, "%s's variants",
              variants[i].element);
    }
    for (uint32_t i = 0; i < pc; i++) {
        if (strcmp(props[i].name, "mark") == 0)
            CHECK(words(props[i].choices) == KUI_MARK_COUNT, "marks");
        if (strcmp(props[i].name, "font") == 0)
            CHECK(words(props[i].choices) == KUI_FONT_COUNT, "fonts");
        if (strcmp(props[i].name, "placement") == 0)
            CHECK(words(props[i].choices) == KUI_PLACE_CORNER + 1, "placements");
        if (strcmp(props[i].name, "bind") == 0)
            CHECK(words(props[i].choices) == KUI_PROP_COUNT - 1, "setter properties");
    }
    CHECK(words(kui_catalog_states()) == 14 && (KUI_ST_WEEKEND >> 13) == 1, "states");
    for (uint32_t t = 0; t < KUI_FONT_COUNT; t++) {     /* the font words are the tokens */
        const char *name = kui_font_name((enum kui_font_token)t);
        const struct kui_cat_prop *font = NULL;
        for (uint32_t i = 0; i < pc; i++)
            if (strcmp(props[i].name, "font") == 0)
                font = &props[i];
        CHECK(font != NULL && strstr(font->choices, name) != NULL, "font %s", name);
    }
    /* the documentation is the catalogue's */
    char *generated = NULL;
    size_t glen = 0;
    FILE *mem = open_memstream(&generated, &glen);
    catalog_doc(mem);
    fclose(mem);
    size_t dlen = 0;
    char *doc = read_file(doc_path, &dlen);
    CHECK(doc != NULL && dlen == glen && memcmp(doc, generated, glen) == 0,
          "%s differs from the catalogue: run make kui-catalog-doc", doc_path);
    free(doc);
    free(generated);
}

/* ----------------------------------------------------- the counter -- */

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

static void test_counter(const struct kui_theme *dark)
{
    kui_layout *layout = NULL;
    struct kui_layout_error e;
    int r = kui_layout_load(counter_layout_xml, sizeof counter_layout_xml - 1, &layout, &e);
    CHECK(r == 0, "the counter's file: %d, line %u: %s", r, e.line, e.message);
    if (r != 0)
        return;
    char *saved = NULL;
    size_t length = 0;
    CHECK(kui_layout_save(layout, &saved, &length) == 0 && length == sizeof counter_layout_xml - 1
          && memcmp(saved, counter_layout_xml, length) == 0,
          "the counter's file isn't canonical:\n%s", saved != NULL ? saved : "(none)");
    free(saved);
    /* the same pixels and meaning, both ways, in several states */
    for (int round = 0; round < 3; round++) {
        struct counter s = { .count = round * 7, .timer = round == 2 ? 3 : 0 };
        kui_ui *a = new_ui(), *b = new_ui();
        kui_set_theme(a, dark);
        kui_set_theme(b, dark);
        if (round == 1) {
            kui_set_scale(a, 150);
            kui_set_scale(b, 150);
        }
        kui_begin(a, 400, 300);
        counter_view(a, &s, NULL);
        CHECK(kui_end(a) == 0, "C view");
        kui_begin(b, 400, 300);
        counter_layout_view(b, &s, layout);
        CHECK(kui_end(b) == 0, "file view");
        struct canvas ca, cb;
        canvas_init(&ca, 400, 300);
        canvas_init(&cb, 400, 300);
        kui_paint(a, &ca.s, true);
        kui_paint(b, &cb.s, true);
        CHECK(memcmp(ca.pixels, cb.pixels, 400 * 300 * 4) == 0,
              "round %d: the file's counter draws other pixels than the C one", round);
        char ma[4096], mb[4096];
        kui_meaning(a, ma, sizeof ma);
        kui_meaning(b, mb, sizeof mb);
        CHECK(strcmp(ma, mb) == 0, "round %d: meaning trees differ:\n%s\n---\n%s", round, ma, mb);
        /* its messages: Add one sends "add"'s number */
        kui_id add = EXAMPLE_ID("counter", "buttons", "add");
        CHECK(kui_act(b, add, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0, "press");
        struct kui_msg m;
        CHECK(kui_message(b, &m) && m.msg == COUNTER_ADD, "Add one's message");
        free(ca.pixels);
        free(cb.pixels);
        kui_destroy(a);
        kui_destroy(b);
    }
    CHECK(counter_selftest() == 0, "the counter's self-test, both ways");
    kui_layout_free(layout);
}

/* -------------------------------------- the preview and inspector -- */

/* TK8c: the counter's file previewed without its app - samples for its
 * bound values - draws the C counter's pixels exactly; what has no
 * sample is named; a slot is a placeholder; bad options are refused. */
static void test_preview(const struct kui_theme *dark)
{
    kui_layout *layout = NULL;
    struct kui_layout_error e;
    CHECK(kui_layout_load(counter_layout_xml, sizeof counter_layout_xml - 1, &layout, &e) == 0,
          "the counter's file");
    if (layout == NULL)
        return;
    struct counter s = { .count = 7 };
    kui_ui *a = new_ui();
    kui_set_theme(a, dark);
    kui_set_scale(a, 150);
    kui_begin(a, 400, 300);
    counter_view(a, &s, NULL);
    CHECK(kui_end(a) == 0, "C view");
    struct canvas ca, cb;
    canvas_init(&ca, 400, 300);
    canvas_init(&cb, 400, 300);
    kui_paint(a, &ca.s, true);
    static const struct kui_preview_sample samples[] = {
        { "count", "7" }, { "nothing", "false" }, { "counting", "false" },
    };
    char missing[256] = "x";
    struct kui_preview p = { .size = sizeof p, .theme = dark, .scale = 150, .samples = samples,
                             .sample_count = 3, .missing = missing,
                             .missing_size = sizeof missing };
    CHECK(kui_layout_preview(layout, &p, &cb.s) == 0, "the preview");
    CHECK(memcmp(ca.pixels, cb.pixels, 400 * 300 * 4) == 0,
          "the preview draws other pixels than the C counter");
    CHECK(missing[0] == '\0', "nothing missing: %s", missing);
    /* the same file previewed twice more: it installs into each preview */
    p.sample_count = 1;
    CHECK(kui_layout_preview(layout, &p, &cb.s) == 0, "a second preview");
    CHECK(strcmp(missing, "nothing counting") == 0, "missing: %s", missing);
    struct kui_preview_sample bad = { "count", "seven" };
    p.samples = &bad;
    CHECK(kui_layout_preview(layout, &p, &cb.s) == 0 && strstr(missing, "nothing") != NULL,
          "a text sample stays text: %s", missing);
    p.scale = 20;
    CHECK(kui_layout_preview(layout, &p, &cb.s) == -EINVAL, "a scale of 20%%");
    p.scale = 100;
    p.size = 4;
    CHECK(kui_layout_preview(layout, &p, &cb.s) == -EINVAL, "an old size");
    CHECK(kui_layout_preview(NULL, &p, &cb.s) == -EINVAL, "no file");
    kui_layout_free(layout);

    /* a slot: never the program's code, a placeholder with its name */
    static const char slotted[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<kui-layout version=\"1\">\n"
        "  <column key=\"top\" width=\"*\" height=\"*\">\n"
        "    <slot key=\"rows\"/>\n"
        "  </column>\n"
        "</kui-layout>\n";
    CHECK(kui_layout_load(slotted, sizeof slotted - 1, &layout, &e) == 0,
          "the slotted file: line %u: %s", e.line, e.message);
    if (layout != NULL) {
        struct kui_preview q = { .size = sizeof q };
        CHECK(kui_layout_preview(layout, &q, &cb.s) == 0, "a slot's preview");
        bool marked = false;            /* the placeholder's frame is drawn */
        for (size_t i = 0; i < 400 * 300 && !marked; i++)
            marked = cb.pixels[i] != cb.pixels[0];
        CHECK(marked, "the slot's placeholder is drawn");
        kui_layout_free(layout);
    }
    free(ca.pixels);
    free(cb.pixels);

    /* the inspector: off unless allowed; then one element's facts */
    kui_id add = EXAMPLE_ID("counter", "buttons", "add");
    char *text = NULL;
    size_t length = 0;
    CHECK(!kui_inspect_allowed(a) && kui_inspect(a, add, &text, &length) == -EACCES && text == NULL,
          "the inspector is off");
    kui_set_inspect(a, true);
    CHECK(kui_inspect(a, add, &text, &length) == 0 && text != NULL, "inspect Add one");
    if (text != NULL) {
        CHECK(strncmp(text, "kui-inspect 1\nelement button\n", 29) == 0 &&
              strstr(text, "\nfont = ") == NULL &&
              strstr(text, "\ntext = Add one\n") != NULL &&
              strstr(text, "\nvariant = primary\n") != NULL &&
              strstr(text, "\nrect ") != NULL && strstr(text, "\nmsg ") != NULL &&
              strlen(text) == length, "the inspector's text:\n%s", text);
        free(text);
    }
    CHECK(kui_inspect(a, 12345, &text, &length) == -ENOENT, "no such element");
    kui_destroy(a);

    /* a password box's text never comes out */
    kui_ui *pw = new_ui();
    kui_set_inspect(pw, true);
    kui_begin(pw, 300, 100);
    kui_password(pw, "hunter2", KUI_KEY("pw"), .msg = 1, .name = "Password");
    CHECK(kui_end(pw) == 0, "password frame");
    CHECK(kui_inspect(pw, kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("pw")),
                      &text, &length) == 0 && text != NULL, "inspect a password box");
    if (text != NULL) {
        CHECK(strstr(text, "hunter2") == NULL && strstr(text, "(hidden)") != NULL,
              "the password came out:\n%s", text);
        free(text);
    }
    kui_destroy(pw);
}

/* ------------------------------------------- elements by name (TK6) -- */

/* The counter described with kui_element, as a binding does it. */
static void counter_element_view(kui_ui *ui, const struct counter *s)
{
    char count[16], why[160];
    snprintf(count, sizeof count, "%d", (int)s->count);
#define EL(name, msg, ...) do {                                                   \
        struct kui_attr a_[] = { __VA_ARGS__ };                                   \
        int r_ = kui_element(ui, name, a_, sizeof a_ / sizeof a_[0], msg, NULL,   \
                             why, sizeof why);                                    \
        CHECK(r_ >= 0, "<%s>: %d %s", name, r_, why);                             \
    } while (0)
    EL("column", 0, { "key", "counter" }, { "width", "*" }, { "height", "*" }, { "pad", "24" },
       { "gap", "16" }, { "align-x", "center" }, { "align-y", "center" });
    EL("text", 0, { "key", "count" }, { "font", "display" }, { "text", count });
    EL("row", 0, { "key", "buttons" }, { "gap", "8" });
    EL("button", COUNTER_ADD, { "key", "add" }, { "variant", "primary" }, { "text", "Add one" });
    EL("button", COUNTER_RESET, { "key", "reset" }, { "text", "Reset" },
       { "disabled", s->count == 0 ? "true" : "false" });
    kui_element_close(ui);
    EL("row", 0, { "key", "history" }, { "gap", "8" });
    EL("button", COUNTER_UNDO, { "key", "undo" }, { "variant", "flat" }, { "text", "Undo" });
    EL("button", COUNTER_REDO, { "key", "redo" }, { "variant", "flat" }, { "text", "Redo" });
    kui_element_close(ui);
    EL("switch", COUNTER_AUTO, { "key", "auto" }, { "checked", s->timer != 0 ? "true" : "false" },
       { "text", "Count by itself" });
    kui_element_close(ui);
#undef EL
}

static void test_elements(const struct kui_theme *dark)
{
    /* The same pixels and meaning as the C view. */
    for (int round = 0; round < 3; round++) {
        struct counter s = { .count = round * 7, .timer = round == 2 ? 3 : 0 };
        kui_ui *a = new_ui(), *b = new_ui();
        kui_set_theme(a, dark);
        kui_set_theme(b, dark);
        if (round == 1) {
            kui_set_scale(a, 150);
            kui_set_scale(b, 150);
        }
        kui_begin(a, 400, 300);
        counter_view(a, &s, NULL);
        CHECK(kui_end(a) == 0, "C view");
        kui_begin(b, 400, 300);
        counter_element_view(b, &s);
        CHECK(kui_end(b) == 0, "element view");
        struct canvas ca, cb;
        canvas_init(&ca, 400, 300);
        canvas_init(&cb, 400, 300);
        kui_paint(a, &ca.s, true);
        kui_paint(b, &cb.s, true);
        CHECK(memcmp(ca.pixels, cb.pixels, 400 * 300 * 4) == 0,
              "round %d: kui_element's counter draws other pixels than the C one", round);
        char ma[4096], mb[4096];
        kui_meaning(a, ma, sizeof ma);
        kui_meaning(b, mb, sizeof mb);
        CHECK(strcmp(ma, mb) == 0, "round %d: meaning trees differ:\n%s\n---\n%s", round, ma, mb);
        kui_id add = EXAMPLE_ID("counter", "buttons", "add");
        CHECK(kui_act(b, add, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0, "press");
        struct kui_msg m;
        CHECK(kui_message(b, &m) && m.msg == COUNTER_ADD, "Add one's message");
        free(ca.pixels);
        free(cb.pixels);
        kui_destroy(a);
        kui_destroy(b);
    }

    /* Refusals: nothing is added and the frame still ends cleanly. */
    kui_ui *ui = new_ui();
    char why[160];
    struct kui_attr one = { "key", "x" };
    CHECK(kui_element(ui, "column", &one, 1, 0, NULL, why, sizeof why) == -EBUSY,
          "outside a frame");
    kui_begin(ui, 300, 200);
    static const struct { const char *element; struct kui_attr a[2]; uint32_t n; } bad[] = {
        { "nosuch", { { "key", "a" } }, 1 },
        { "image", { { "key", "a" } }, 1 },
        { "custom", { { "key", "a" } }, 1 },
        { "slot", { { "key", "a" } }, 1 },
        { "button", { { "msg", "add" } }, 1 },
        { "button", { { "template", "mine" } }, 1 },
        { "button", { { "nosuch", "1" } }, 1 },
        { "button", { { "key", "a" }, { "key", "b" } }, 2 },
        { "button", { { "key", "kui-title" } }, 1 },
        { "button", { { "key", "bad name" } }, 1 },
        { "button", { { "variant", "loud" } }, 1 },
        { "column", { { "gap", "-1" } }, 1 },
        { "column", { { "gap", "lots" } }, 1 },
        { "column", { { "width", "wide" } }, 1 },
        { "column", { { "background", "#12" } }, 1 },
        { "switch", { { "checked", "yes" } }, 1 },
        { "menu", { { "anchor", "nothing-yet" } }, 1 },
        { "button", { { NULL, "x" } }, 1 },
        { "button", { { "text", NULL } }, 1 },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        uint32_t before = kui_element_count(ui);
        why[0] = '\0';
        int r = kui_element(ui, bad[i].element, bad[i].a, bad[i].n, 0, NULL, why, sizeof why);
        CHECK(r == -EINVAL && why[0] != '\0', "bad element %zu accepted (%d)", i, r);
        CHECK(kui_element_count(ui) == before, "bad element %zu added something", i);
    }
    CHECK(kui_element(ui, "button", NULL, 1, 0, NULL, why, sizeof why) == -EINVAL, "NULL attrs");
    struct kui_attr many[KUI_ELEMENT_ATTRS + 1];
    for (size_t i = 0; i < sizeof many / sizeof many[0]; i++)
        many[i] = (struct kui_attr){ "key", "a" };
    CHECK(kui_element(ui, "button", many, KUI_ELEMENT_ATTRS + 1, 0, NULL, why, sizeof why) ==
          -EINVAL, "too many properties");
    char *huge = malloc(KUI_LAYOUT_VALUE_MAX + 1);
    if (huge != NULL) {
        memset(huge, 'a', KUI_LAYOUT_VALUE_MAX);
        huge[KUI_LAYOUT_VALUE_MAX] = '\0';
        struct kui_attr t = { "text", huge };
        CHECK(kui_element(ui, "text", &t, 1, 0, NULL, why, sizeof why) == -EINVAL,
              "a value past KUI_LAYOUT_VALUE_MAX");
        free(huge);
    }
    /* "{name}" is literal here; why may be NULL */
    struct kui_attr lit = { "text", "{count}" };
    CHECK(kui_element(ui, "text", &lit, 1, 0, NULL, NULL, 0) == KUI_ELEMENT_LEAF, "literal {");
    /* an anchor names an earlier key; a shut expander has no children */
    struct kui_attr btn[] = { { "key", "opener" }, { "text", "Open" } };
    CHECK(kui_element(ui, "button", btn, 2, 0, NULL, why, sizeof why) == KUI_ELEMENT_LEAF, "button");
    struct kui_attr menu[] = { { "key", "m" }, { "anchor", "opener" } };
    CHECK(kui_element(ui, "menu", menu, 2, 0, NULL, why, sizeof why) == KUI_ELEMENT_OPEN,
          "menu under its anchor: %s", why);
    CHECK(kui_element_close(ui) == 0, "close the menu");
    struct kui_attr shut[] = { { "key", "e" }, { "text", "More" }, { "open", "false" } };
    CHECK(kui_element(ui, "expander", shut, 3, 0, NULL, why, sizeof why) == KUI_ELEMENT_SHUT,
          "a shut expander");
    struct kui_attr open_[] = { { "key", "e2" }, { "text", "More" }, { "open", "true" } };
    CHECK(kui_element(ui, "expander", open_, 3, 0, NULL, why, sizeof why) == KUI_ELEMENT_OPEN,
          "an open expander");
    CHECK(kui_element_close(ui) == 0, "close the expander");
    /* a list gives the items in sight */
    struct kui_element_out lo = { .range = { 99, 99 } };
    struct kui_attr list[] = { { "key", "l" }, { "count", "500" }, { "item-height", "20" },
                               { "height", "100" } };
    CHECK(kui_element(ui, "list", list, 4, 0, &lo, why, sizeof why) == KUI_ELEMENT_OPEN,
          "a list: %s", why);
    struct kui_range r = lo.range;
    CHECK(lo.id != 0, "the list's id");
    CHECK(r.first == 0 && r.count > 0 && r.count <= 500, "the list's range %u+%u", r.first, r.count);
    for (uint32_t i = r.first; i < r.first + r.count; i++) {
        char key[16], value[16];
        snprintf(key, sizeof key, "i%u", i);
        snprintf(value, sizeof value, "%u", i);
        struct kui_attr item[] = { { "key", key }, { "value", value } };
        CHECK(kui_element(ui, "item", item, 2, 0, NULL, why, sizeof why) == KUI_ELEMENT_OPEN,
              "item %u: %s", i, why);
        struct kui_attr t = { "text", value };
        kui_element(ui, "text", &t, 1, 0, NULL, why, sizeof why);
        kui_element_close(ui);
    }
    CHECK(kui_element_close(ui) == 0, "close the list");
    CHECK(kui_end(ui) == 0, "the frame survives every refusal");

    /* an open left open fails the frame; a close too many fails it */
    kui_begin(ui, 300, 200);
    CHECK(kui_element(ui, "column", &one, 1, 0, NULL, why, sizeof why) == KUI_ELEMENT_OPEN, "open");
    CHECK(kui_end(ui) == -EINVAL, "an element left open");
    kui_begin(ui, 300, 200);
    CHECK(kui_element_close(ui) == -EINVAL, "a close without an open");
    CHECK(kui_end(ui) == -EINVAL, "... fails the frame");
    /* KUI_MAX_DEPTH open at most */
    kui_begin(ui, 300, 200);
    int last = 0, opened = 0;
    for (int i = 0; i < KUI_MAX_DEPTH + 4 && last >= 0; i++)
        if ((last = kui_element(ui, "column", NULL, 0, 0, NULL, why, sizeof why)) == KUI_ELEMENT_OPEN)
            opened++;
    CHECK(last == -E2BIG || last == -EINVAL || opened <= KUI_MAX_DEPTH, "depth bound (%d, %d)",
          last, opened);
    while (opened-- > 0)
        kui_element_close(ui);
    (void)kui_end(ui);
    kui_destroy(ui);
}

/* ------------------------------------------------- built-in templates -- */

static bool same_props(const struct kui_props *a, const struct kui_props *b)
{
    return a->flags == b->flags && a->width.mode == b->width.mode &&
           a->width.value == b->width.value && a->height.mode == b->height.mode &&
           a->height.value == b->height.value && a->min_width == b->min_width &&
           a->max_width == b->max_width && a->min_height == b->min_height &&
           a->max_height == b->max_height && memcmp(&a->pad, &b->pad, sizeof a->pad) == 0 &&
           a->gap == b->gap && a->align_x == b->align_x && a->align_y == b->align_y &&
           a->columns == b->columns && a->variant == b->variant &&
           a->background.kind == b->background.kind && a->background.value == b->background.value &&
           a->border.kind == b->border.kind && a->border.value == b->border.value &&
           a->color.kind == b->color.kind && a->color.value == b->color.value &&
           a->radius == b->radius && a->font == b->font && a->text_align == b->text_align &&
           a->checked == b->checked && a->mark == b->mark && a->value == b->value &&
           a->min == b->min && a->max == b->max && a->step == b->step &&
           a->warn_at == b->warn_at && a->danger_at == b->danger_at &&
           a->max_length == b->max_length && a->count == b->count &&
           a->item_height == b->item_height && a->item_width == b->item_width &&
           a->level == b->level && a->placement == b->placement && a->at_x == b->at_x &&
           a->at_y == b->at_y;
}

static void test_builtin_templates(void)
{
    const struct kui_template *seen[256];
    uint32_t seen_count = 0, checked = 0;
    for (uint32_t kind = 1; kind < KUI_KIND_COUNT; kind++)
        for (uint32_t variant = 0; variant < 16; variant++) {
            const struct kui_template *t = kui_template_builtin((enum kui_kind)kind,
                                                                (uint8_t)variant);
            bool dup = t == NULL;
            for (uint32_t i = 0; i < seen_count && !dup; i++)
                dup = seen[i] == t;
            if (dup || seen_count == 256)
                continue;
            seen[seen_count++] = t;
            char *text = NULL;
            size_t length = 0;
            int r = kui_template_save(t, &text, &length);
            CHECK(r == 0, "saving the built-in template %s: %d", t->name, r);
            if (r != 0)
                continue;
            kui_layout *l = NULL;
            struct kui_layout_error e;
            r = kui_layout_load(text, length, &l, &e);
            CHECK(r == 0, "loading %s again: line %u: %s\n%s", t->name, e.line, e.message, text);
            const struct kui_template *back = r == 0 ? kui_layout_template(l, t->name) : NULL;
            CHECK(r != 0 || back != NULL, "%s isn't in its own file", t->name);
            if (back != NULL) {
                CHECK(back->part_count == t->part_count, "%s: parts", t->name);
                for (uint32_t i = 0; i < t->part_count && i < back->part_count; i++) {
                    const struct kui_part *a = &t->parts[i], *b = &back->parts[i];
                    CHECK(a->kind == b->kind && a->depth == b->depth && a->source == b->source &&
                          a->flags == b->flags && a->bind == b->bind && a->fill == b->fill &&
                          a->show == b->show, "%s part %u: its kind, place or roles", t->name, i);
                    CHECK(same_props(&a->props, &b->props), "%s part %u: its properties",
                          t->name, i);
                    CHECK(a->source != KUI_SRC_TEXT || strcmp(a->text, b->text) == 0,
                          "%s part %u: its text", t->name, i);
                    CHECK(a->setter_count == b->setter_count &&
                          (a->setter_count == 0 ||
                           memcmp(a->setters, b->setters,
                                  a->setter_count * sizeof *a->setters) == 0),
                          "%s part %u: its setters", t->name, i);
                }
                /* and saved again: the same text */
                char *again = NULL;
                size_t again_length = 0;
                CHECK(kui_layout_save(l, &again, &again_length) == 0 &&
                      again_length == length && memcmp(again, text, length) == 0,
                      "%s: saving the loaded template gives other text", t->name);
                free(again);
            }
            kui_layout_free(l);
            free(text);
            checked++;
        }
    CHECK(checked >= 30, "only %u built-in templates checked", checked);
    templates_checked = checked;
}

/* --------------------------------------------------- a file with all -- */

static const char every_body[] =
    "<!-- every element a layout file may hold -->\n"
    "<kui-layout version=\"1\">\n"
    "  <class name=\"loud\">\n"
    "    <set when=\"hot\" unless=\"disabled\" background=\"accent-hover\" color=\"on-accent\"/>\n"
    "    <set when=\"pressed\" background=\"alpha(accent, 128)\" radius=\"radius-card\"/>\n"
    "    <set border=\"mix(window, warning, 64)\" font=\"strong\" visible=\"true\"/>\n"
    "  </class>\n"
    "  <class name=\"empty-class\"/>\n"
    "  <template name=\"round\">\n"
    "    <stack width=\"80\" height=\"30\" align-x=\"center\" align-y=\"center\" radius=\"15\" "
    "background=\"accent\" bind=\"background border\">\n"
    "      <set when=\"hot\" background=\"accent-hover\"/>\n"
    "      <text source=\"label\" color=\"on-accent\" font=\"strong\"/>\n"
    "      <mark width=\"8\" height=\"8\" mark=\"dot\" part=\"ring\"/>\n"
    "      <text>&#x2192; &amp; more</text>\n"
    "    </stack>\n"
    "  </template>\n"
    "  <column key=\"all\" width=\"*\" height=\"*\" pad=\"8,4\" gap=\"4\">\n"
    "    <command key=\"save\" name=\"Save\" shortcut=\"Ctrl+Shift+S\" msg=\"go\" value=\"3\"/>\n"
    "    <menubar key=\"bar\">\n"
    "      <menu-title key=\"file\" checked=\"{menu-open}\" msg=\"menu\">File</menu-title>\n"
    "    </menubar>\n"
    "    <toolbar key=\"tools\" gap=\"6\">\n"
    "      <button key=\"icon\" variant=\"icon\" mark=\"search\" name=\"Find\" msg=\"go\" "
    "tooltip=\"Find a file\" shortcut=\"Ctrl+F\"/>\n"
    "      <button key=\"round\" template=\"round\" classes=\"loud\" msg=\"go\">Round</button>\n"
    "      <separator-v key=\"sv\"/>\n"
    "      <field key=\"find\" variant=\"search\" placeholder=\"Find\" max-length=\"40\" "
    "msg=\"typed\">{query}</field>\n"
    "    </toolbar>\n"
    "    <toolbar-line/>\n"
    "    <infobar key=\"info\" status=\"warning\" msg=\"close\">Careful &lt;here&gt;</infobar>\n"
    "    <row key=\"r\" gap=\"8\" align-y=\"center\">\n"
    "      <checkbox key=\"cb\" checked=\"true\" msg=\"go\">Check</checkbox>\n"
    "      <switch key=\"sw\" msg=\"go\">Switch</switch>\n"
    "      <radio key=\"ra\" checked=\"{chosen}\" msg=\"go\">Radio</radio>\n"
    "      <link key=\"li\" value=\"7\" msg=\"go\">A link</link>\n"
    "      <badge key=\"ba\">3</badge>\n"
    "      <badge key=\"bw\" variant=\"warning\"/>\n"
    "      <spinner key=\"sp\" value=\"{turn}\"/>\n"
    "    </row>\n"
    "    <grid key=\"g\" columns=\"3\" gap=\"4\">\n"
    "      <progress key=\"pr\" value=\"60\" max=\"100\" warn-at=\"70\" danger-at=\"90\" width=\"120\"/>\n"
    "      <slider key=\"sl\" value=\"{volume}\" min=\"0\" max=\"100\" step=\"5\" msg=\"go\" width=\"120\"/>\n"
    "      <spinbox key=\"sb\" value=\"3\" min=\"0\" max=\"9\" msg=\"go\"/>\n"
    "      <time-picker key=\"tp\" value=\"870\" msg=\"go\"/>\n"
    "      <password key=\"pw\" placeholder=\"Password\" msg=\"go\"/>\n"
    "      <textarea key=\"ta\" height=\"60\" msg=\"go\">two&#10;lines</textarea>\n"
    "    </grid>\n"
    "    <segmented key=\"seg\">\n"
    "      <segment key=\"s1\" checked=\"true\" msg=\"go\">Day</segment>\n"
    "      <segment key=\"s2\" msg=\"go\">Week</segment>\n"
    "    </segmented>\n"
    "    <row key=\"tabs\">\n"
    "      <tab key=\"t1\" checked=\"true\" variant=\"page\" msg=\"go\">One</tab>\n"
    "      <tab key=\"t2\" variant=\"page\" msg=\"go\">Two</tab>\n"
    "    </row>\n"
    "    <tab-page key=\"page\" height=\"auto\">\n"
    "      <nav key=\"nav\" mark=\"check\" checked=\"true\" msg=\"go\">Home</nav>\n"
    "      <dropdown key=\"dd\" msg=\"go\">Medium</dropdown>\n"
    "      <crumb key=\"cr\" value=\"0\" msg=\"go\">Home</crumb>\n"
    "      <header key=\"he\" checked=\"true\" variant=\"descending\" msg=\"go\">Name</header>\n"
    "      <disclosure key=\"di\" checked=\"true\" msg=\"go\"/>\n"
    "      <swatch key=\"swa\" value=\"1\" background=\"#FF3366\" msg=\"go\"/>\n"
    "      <splitter key=\"spl\" variant=\"rows\" value=\"120\" msg=\"go\"/>\n"
    "      <box key=\"bx\" width=\"10\" height=\"10\" background=\"#80FF0000\" border=\"none\"/>\n"
    "      <mark key=\"mk\" mark=\"chevron-right\" width=\"10\" height=\"10\" color=\"text-2\"/>\n"
    "      <text key=\"para\" wrap=\"true\" text-align=\"center\" width=\"200\"> {{braces} stay </text>\n"
    "      <text key=\"spaces\" text=\"  kept  \"/>\n"
    "    </tab-page>\n"
    "    <card key=\"card\" gap=\"4\">\n"
    "      <group key=\"grp\" title=\"Group\">\n"
    "        <expander key=\"ex\" open=\"{open}\" msg=\"go\" text=\"More\">\n"
    "          <text key=\"inside\">Inside</text>\n"
    "        </expander>\n"
    "        <expander key=\"shut\" open=\"false\" msg=\"go\" text=\"Shut\">\n"
    "          <text key=\"hidden\">Hidden</text>\n"
    "        </expander>\n"
    "      </group>\n"
    "    </card>\n"
    "    <scroll key=\"sc\" height=\"40\" clip=\"true\">\n"
    "      <slot key=\"rows\" width=\"*\"/>\n"
    "    </scroll>\n"
    "    <stack key=\"st\">\n"
    "      <empty key=\"em\" title=\"Nothing\" hint=\"{hint}\" mark=\"check\" height=\"60\"/>\n"
    "    </stack>\n"
    "    <statusbar key=\"status\">\n"
    "      <text>Ready</text>\n"
    "    </statusbar>\n"
    "    <menu key=\"filemenu\" anchor=\"file\" msg=\"close\">\n"
    "      <menu-item key=\"open\" detail=\"Ctrl+O\" msg=\"go\">Open</menu-item>\n"
    "      <menu-separator/>\n"
    "      <menu-item key=\"recent\" variant=\"submenu\" msg=\"go\">Recent</menu-item>\n"
    "    </menu>\n"
    "    <layer key=\"tip\" variant=\"tooltip\" placement=\"at\" at-x=\"{x}\" at-y=\"20\">\n"
    "      <text>Tip</text>\n"
    "    </layer>\n"
    "    <dialog key=\"dlg\" title=\"{title}\" msg=\"close\" gap=\"8\">\n"
    "      <text>Sure?</text>\n"
    "      <row gap=\"8\">\n"
    "        <button key=\"no\" msg=\"close\">No</button>\n"
    "        <button key=\"yes\" variant=\"primary\" msg=\"go\">Yes</button>\n"
    "      </row>\n"
    "    </dialog>\n"
    "  </column>\n"
    "</kui-layout>\n";

enum { M_MENU = 1, M_GO, M_TYPED, M_CLOSE };
static const struct kui_layout_msg every_msgs[] = {
    { "menu", M_MENU }, { "go", M_GO }, { "typed", M_TYPED }, { "close", M_CLOSE },
};

static int slot_calls;
static const char *every_text(void *user, const char *name)
{
    (void)user;
    if (strcmp(name, "query") == 0) return "kovalen";
    if (strcmp(name, "hint") == 0) return "Add something";
    if (strcmp(name, "title") == 0) return "Delete it?";
    return NULL;
}

static bool every_number(void *user, const char *name, int64_t *v)
{
    bool open = user != NULL && *(bool *)user;
    if (strcmp(name, "open") == 0) *v = open;
    else if (strcmp(name, "menu-open") == 0) *v = 1;
    else if (strcmp(name, "chosen") == 0) *v = 1;
    else if (strcmp(name, "turn") == 0) *v = 250;
    else if (strcmp(name, "volume") == 0) *v = 5000;   /* kept in range by the slider */
    else if (strcmp(name, "x") == 0) *v = 30;
    else return false;
    return true;
}

static void every_slot(void *user, kui_ui *ui, const char *name)
{
    (void)user;
    slot_calls++;
    CHECK(strcmp(name, "rows") == 0, "slot %s", name);
    kui_text(ui, "From the program", KUI_KEY("program"));
}

static void test_every(const struct kui_theme *dark)
{
    size_t length = strlen(every_body);
    kui_layout *l = NULL;
    struct kui_layout_error e;
    int r = kui_layout_load(every_body, length, &l, &e);
    CHECK(r == 0, "the file with every element: %d, line %u: %s", r, e.line, e.message);
    if (r != 0)
        return;
    /* save, load, save: a fixed point */
    char *one = NULL, *two = NULL;
    size_t n1 = 0, n2 = 0;
    kui_layout *l2 = NULL;
    CHECK(kui_layout_save(l, &one, &n1) == 0, "save");
    CHECK(one != NULL && kui_layout_load(one, n1, &l2, &e) == 0, "load the saved: line %u: %s",
          e.line, e.message);
    CHECK(l2 != NULL && kui_layout_save(l2, &two, &n2) == 0 && n1 == n2 &&
          memcmp(one, two, n1) == 0, "save(load(save)) differs:\n%s\n---\n%s", one, two);
    CHECK(one != NULL && strstr(one, "<text key=\"spaces\" text=\"  kept  \"/>") != NULL &&
          strstr(one, ">{{braces} stay</text>") != NULL &&
          strstr(one, "two\nlines</textarea>") != NULL &&
          strstr(one, ">&#8594;") == NULL && strstr(one, ">\xE2\x86\x92 &amp; more</text>") != NULL,
          "text kept as written:\n%s", one);
    free(one);
    free(two);
    kui_layout_free(l2);

    /* described: no errors; the slot filled; the shut expander's content
     * left out; the menu placed by its anchor */
    kui_ui *ui = new_ui();
    kui_set_theme(ui, dark);
    CHECK(kui_layout_install(ui, l) == 0, "install");
    CHECK(kui_layout_install(ui, l) == -EEXIST, "install twice");
    bool open = true;
    struct kui_layout_binding b = { .size = sizeof b, .msgs = every_msgs, .msg_count = 4,
                                    .user = &open, .text = every_text, .number = every_number,
                                    .slot = every_slot };
    slot_calls = 0;
    kui_begin(ui, 1000, 900);
    r = kui_layout_view(ui, l, &b);
    CHECK(r == 0, "view: %d", r);
    r = kui_end(ui);
    CHECK(r == 0, "kui_end: %d", r);
    CHECK(slot_calls == 1, "the slot filled once (%d)", slot_calls);
    char meaning[16384];
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "From the program") != NULL && strstr(meaning, "Inside") != NULL &&
          strstr(meaning, "Hidden") == NULL && strstr(meaning, "kovalen") != NULL &&
          strstr(meaning, "Delete it?") != NULL, "meaning:\n%s", meaning);
    kui_id all = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("all"));
    struct gfx_rect title, menu;
    kui_id file = kui_child_id(kui_child_id(all, kui_key("bar")), kui_key("file"));
    CHECK(kui_rect_of(ui, file, &title), "the menu title");
    /* a layer's parent is the window, wherever it is described */
    kui_id root = kui_child_id(0, kui_key("kui-root"));
    CHECK(kui_rect_of(ui, kui_child_id(root, kui_key("filemenu")), &menu), "the menu");
    CHECK(menu.y >= title.y + title.h - 1 && menu.x == title.x,
          "the menu sits under its anchor: %d,%d vs %d,%d+%d", menu.x, menu.y, title.x, title.y,
          title.h);
    /* the bound value was kept in the slider's range? (the core clamps) and
     * messages come out with the program's numbers */
    kui_id find = kui_child_id(kui_child_id(all, kui_key("tools")), kui_key("find"));
    CHECK(kui_act_text(ui, find, "x", 1, KUI_SOURCE_PERSON, 0) == 0, "typing");
    struct kui_msg m;
    bool typed = false;
    while (kui_message(ui, &m))
        typed = typed || m.msg == M_TYPED;
    CHECK(typed, "the field's message");
    /* the template and the class are the file's */
    kui_destroy(ui);

    /* missing things are reported, and the rest still described */
    ui = new_ui();
    struct kui_layout_binding partial = { .size = sizeof partial, .msgs = every_msgs,
                                          .msg_count = 1, .user = &open, .text = every_text,
                                          .number = every_number, .slot = every_slot };
    kui_begin(ui, 1000, 900);
    r = kui_layout_view(ui, l, &partial);   /* messages missing; not installed */
    CHECK(r == -ENOENT, "missing messages and templates: %d", r);
    r = kui_end(ui);
    CHECK(r == -ENOENT, "the classes weren't installed: %d", r);
    kui_begin(ui, 1000, 900);
    CHECK(kui_layout_view(ui, l, NULL) == -EINVAL, "no binding at all");
    kui_end(ui);
    struct kui_layout_binding small = { .size = 4 };
    kui_begin(ui, 1000, 900);
    CHECK(kui_layout_view(ui, l, &small) == -EINVAL, "a binding too short");
    kui_end(ui);
    CHECK(kui_layout_view(NULL, l, &b) == -EINVAL && kui_layout_view(ui, NULL, &b) == -EINVAL,
          "NULLs");
    kui_destroy(ui);
    kui_layout_free(l);
}

/* ----------------------------------------------------------- refusals -- */

#define HEAD "<kui-layout version=\"1\">\n"

static void refused(const char *text, size_t length, int error, uint32_t line, const char *why)
{
    kui_layout *l = (kui_layout *)1;
    struct kui_layout_error e;
    memset(&e, 0x55, sizeof e);
    refusals_checked++;
    int r = kui_layout_load(text, length, &l, &e);
    CHECK(r == error && l == NULL, "%.60s: %d (wanted %d)", text, r, error);
    CHECK(line == 0 || e.line == line, "%.60s: line %u (wanted %u): %s", text, e.line, line,
          e.message);
    CHECK(strstr(e.message, why) != NULL, "%.60s: \"%s\" (wanted \"%s\")", text, e.message, why);
    if (r == 0)
        kui_layout_free(l);
}

#define REFUSED(text, line, why) refused((text), sizeof(text) - 1, -EINVAL, (line), (why))


/* K523: installing a layout file is all or nothing. Its second class's
 * name is already taken in the ui: the install is refused and leaves no
 * class or template behind - the first class's name is free again. */
static void test_install_all_or_nothing(void)
{
    static const char body[] =
        "<kui-layout version=\"1\">\n"
        "  <class name=\"first\"><set font=\"strong\"/></class>\n"
        "  <class name=\"taken\"><set font=\"strong\"/></class>\n"
        "  <template name=\"t\"><stack><text source=\"label\"/></stack></template>\n"
        "  <row/>\n"
        "</kui-layout>\n";
    kui_layout *l = NULL;
    struct kui_layout_error e;
    int r = kui_layout_load(body, strlen(body), &l, &e);
    CHECK(r == 0, "load: %d, line %u: %s", r, e.line, e.message);
    if (r != 0)
        return;
    kui_ui *ui = new_ui();
    CHECK(kui_class_add(ui, "taken", NULL, 0) == 0, "the clashing class");
    uint32_t classes = ui->class_count, templates = ui->template_count;
    CHECK(kui_layout_install(ui, l) == -EEXIST, "a taken name refused");
    CHECK(ui->class_count == classes && ui->template_count == templates,
          "a refused install left %u classes, %u templates (was %u, %u)", ui->class_count,
          ui->template_count, classes, templates);
    CHECK(kui_class_add(ui, "first", NULL, 0) == 0, "the first class's name is free again");
    kui_destroy(ui);
    /* on a ui without the clash it installs, and fully */
    ui = new_ui();
    classes = ui->class_count;
    templates = ui->template_count;
    CHECK(kui_layout_install(ui, l) == 0, "install");
    CHECK(ui->class_count == classes + 2 && ui->template_count == templates + 1,
          "installed %u classes, %u templates", ui->class_count - classes,
          ui->template_count - templates);
    kui_destroy(ui);
    /* no room: refused before anything is added */
    ui = new_ui();
    char name[16];
    for (uint32_t i = ui->class_count; i < KUI_MAX_CLASSES - 1; i++) {
        snprintf(name, sizeof name, "c%u", i);
        kui_class_add(ui, name, NULL, 0);
    }
    classes = ui->class_count;
    r = kui_layout_install(ui, l);
    CHECK(r == -E2BIG && ui->class_count == classes,
          "one class's room for two: refused (%d), nothing added (%u, was %u)", r,
          ui->class_count, classes);
    kui_destroy(ui);
    kui_layout_free(l);
}

/* K528: one file in several uis at once, each using its own template ids
 * (the uis have different templates before it); twice in one ui refused;
 * a ui destroyed and a new file loaded (perhaps at the same address) is
 * still told apart. */
static void test_install_many(void)
{
    static const char body[] =
        "<kui-layout version=\"1\">\n"
        "  <class name=\"loud\"><set font=\"strong\"/></class>\n"
        "  <template name=\"t\"><stack><text source=\"label\"/></stack></template>\n"
        "  <button text=\"Go\" template=\"t\" classes=\"loud\"/>\n"
        "</kui-layout>\n";
    kui_layout *l = NULL;
    struct kui_layout_error e;
    CHECK(kui_layout_load(body, strlen(body), &l, &e) == 0, "load: %s", e.message);
    if (l == NULL)
        return;
    const struct kui_template *t = kui_layout_template(l, "t");
    kui_ui *a = new_ui(), *b = new_ui();
    uint32_t spare;
    CHECK(kui_template_add(b, t, &spare) == 0 && kui_template_add(b, t, &spare) == 0,
          "b has two templates first");
    CHECK(kui_layout_install(a, l) == 0 && kui_layout_install(b, l) == 0, "installed in both");
    CHECK(kui_layout_install(a, l) == -EEXIST, "twice in one ui refused");
    kui_ui *uis[2] = { a, b };
    uint32_t want[2] = { a->template_count, b->template_count };
    for (int i = 0; i < 2; i++) {
        kui_begin(uis[i], 200, 60);
        CHECK(kui_layout_view(uis[i], l, NULL) == 0, "view %d", i);
        kui_end(uis[i]);
        uint32_t got = 0;
        for (uint32_t n = 0; n < uis[i]->node_count; n++)
            if (uis[i]->nodes[n].kind == KUI_BUTTON)
                got = uis[i]->nodes[n].p.template_id;
        CHECK(got == want[i], "ui %d: the button's template %u, want %u", i, got, want[i]);
    }
    kui_destroy(a);
    kui_layout_free(l);
    /* a new file is a new file, wherever it lands */
    l = NULL;
    CHECK(kui_layout_load(body, strlen(body), &l, &e) == 0, "reload");
    kui_begin(b, 200, 60);
    CHECK(kui_layout_view(b, l, NULL) == -ENOENT, "a new file isn't installed in b");
    kui_end(b);
    kui_destroy(b);
    /* the limit */
    kui_ui *c = new_ui();
    kui_layout *files[KUI_MAX_LAYOUTS + 1];
    static const char empty[] = "<kui-layout version=\"1\"><row/></kui-layout>";
    int r = 0;
    for (int i = 0; i <= KUI_MAX_LAYOUTS; i++) {
        files[i] = NULL;
        CHECK(kui_layout_load(empty, strlen(empty), &files[i], &e) == 0, "load %d", i);
        r = files[i] == NULL ? -1 : kui_layout_install(c, files[i]);
        CHECK(r == (i < KUI_MAX_LAYOUTS ? 0 : -E2BIG), "file %d: %d", i, r);
    }
    for (int i = 0; i <= KUI_MAX_LAYOUTS; i++)
        kui_layout_free(files[i]);
    kui_destroy(c);
    kui_layout_free(l);
}


/* TK8a: person-only in a file: the column and the button in it are the
 * person's; an agent's press is refused, the person's isn't; saving gives
 * the same bytes. */
static void test_person_only(void)
{
    static const char body[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<kui-layout version=\"1\">\n"
        "  <column key=\"danger\" person-only=\"true\">\n"
        "    <button key=\"wipe\" msg=\"wipe\">Wipe</button>\n"
        "  </column>\n"
        "</kui-layout>\n";
    kui_layout *l = NULL;
    struct kui_layout_error e;
    int r = kui_layout_load(body, strlen(body), &l, &e);
    CHECK(r == 0, "load: %d, line %u: %s", r, e.line, e.message);
    if (r != 0)
        return;
    char *saved = NULL;
    size_t saved_len = 0;
    CHECK(kui_layout_save(l, &saved, &saved_len) == 0 && saved_len == strlen(body) &&
          memcmp(saved, body, saved_len) == 0, "saved again: %.*s", (int)saved_len,
          saved != NULL ? saved : "");
    free(saved);
    static const struct kui_layout_msg msgs[] = { { "wipe", 7 } };
    struct kui_layout_binding b = { .size = sizeof b, .msgs = msgs, .msg_count = 1 };
    kui_ui *ui = new_ui();
    kui_begin(ui, 200, 100);
    CHECK(kui_layout_view(ui, l, &b) == 0, "view");
    CHECK(kui_end(ui) == 0, "end");
    static char text[4096];
    kui_meaning(ui, text, sizeof text);
    const char *wipe = strstr(text, "name=\"Wipe\"");
    CHECK(wipe != NULL && strstr(wipe, " for=person") != NULL, "the button is the person's");
    /* its id, from the meaning tree, as an agent would find it */
    unsigned long long raw = 0;
    const char *at = wipe != NULL ? wipe : text;
    while (at > text && strncmp(at, " id=", 4) != 0)
        at--;
    CHECK(sscanf(at, " id=%llx", &raw) == 1, "the button's id");
    kui_id id = (kui_id)raw;
    CHECK(kui_act(ui, id, KUI_ACT_PRESS, KUI_SOURCE_AGENT, 3) == -EACCES, "an agent's press");
    CHECK(kui_act(ui, id, KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0, "the person's: %s",
          kui_refusal(ui));
    kui_destroy(ui);
    kui_layout_free(l);
}


/* TK9: content-colors in a file and through kui_element (the Lua path):
 * the 65th property, past 1.0's mask. Read, saved back byte for byte, and
 * under high contrast the marked box keeps its red while the other gives
 * way; refused where an element has no colours and on a template's part. */
static void test_content_colors(void)
{
    static const char body[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<kui-layout version=\"1\">\n"
        "  <row key=\"r\">\n"
        "    <box key=\"kept\" width=\"20\" height=\"10\" background=\"#FFFF0000\" content-colors=\"true\"/>\n"
        "    <box key=\"gone\" width=\"20\" height=\"10\" background=\"#FFFF0000\"/>\n"
        "  </row>\n"
        "</kui-layout>\n";
    kui_layout *l = NULL;
    struct kui_layout_error e;
    int r = kui_layout_load(body, strlen(body), &l, &e);
    CHECK(r == 0, "load: %d, line %u: %s", r, e.line, e.message);
    if (r != 0)
        return;
    char *saved = NULL;
    size_t saved_len = 0;
    CHECK(kui_layout_save(l, &saved, &saved_len) == 0 && saved_len == strlen(body) &&
          memcmp(saved, body, saved_len) == 0, "saved again: %.*s", (int)saved_len,
          saved != NULL ? saved : "");
    free(saved);
    kui_ui *ui = new_ui();
    struct kui_choices c = *kui_get_choices(NULL);
    c.high_contrast = true;
    CHECK(kui_set_choices(ui, &c) == 0, "high contrast on");
    struct kui_layout_binding b = { .size = sizeof b };
    kui_begin(ui, 60, 20);
    CHECK(kui_layout_view(ui, l, &b) == 0, "view");
    CHECK(kui_end(ui) == 0, "end");
    struct canvas cv;
    canvas_init(&cv, 60, 20);
    kui_paint(ui, &cv.s, true);
    CHECK((cv.pixels[5 * 60 + 10] & 0xFFFFFFu) == 0xFF0000u, "content-colors: still red (%06x)",
          cv.pixels[5 * 60 + 10] & 0xFFFFFFu);
    uint32_t window = kui_get_theme(ui)->color[KUI_C_WINDOW] & 0xFFFFFFu;
    CHECK((cv.pixels[5 * 60 + 30] & 0xFFFFFFu) == window, "the other: the window (%06x)",
          cv.pixels[5 * 60 + 30] & 0xFFFFFFu);
    free(cv.pixels);
    /* kui_element, as Lua's ui:box{...} passes it */
    char why[160];
    kui_begin(ui, 60, 20);
    struct kui_attr yes[] = { { "key", "k" }, { "background", "#00FF00" },
                              { "content-colors", "true" } };
    CHECK(kui_element(ui, "box", yes, 3, 0, NULL, why, sizeof why) == 0, "kui_element: %s", why);
    struct kui_attr no[] = { { "content-colors", "true" } };
    CHECK(kui_element(ui, "separator", no, 1, 0, NULL, why, sizeof why) == -EINVAL &&
          strstr(why, "no property") != NULL, "a separator has no colours: %s", why);
    kui_end(ui);
    kui_destroy(ui);
    kui_layout_free(l);
    REFUSED(HEAD "<separator content-colors=\"true\"/></kui-layout>", 2, "no property");
    REFUSED(HEAD "<template name=\"t\"><stack content-colors=\"true\"/></template></kui-layout>",
            2, "no property");
    REFUSED(HEAD "<box content-colors=\"maybe\"/></kui-layout>", 2, "");
    const struct kui_cat_element *box = kui_catalog_find("box");
    uint32_t pc = 0;
    const struct kui_cat_prop *props = kui_catalog_props(&pc);
    CHECK(pc >= 65 && strcmp(props[64].name, "content-colors") == 0 &&
          kui_catalog_has(box, 64) && !kui_catalog_has(kui_catalog_find("separator"), 64),
          "the catalogue lists it, past the 64-bit mask");
}

/* K683: wheel-passes (KUI_WHEEL_PASSES, kui 1.6) in the catalogue, the
 * 66th property: on every element that takes track (a custom element; no
 * file or script can make one yet, so it is refused there as track is) and
 * nowhere else; the inspector reports it for a C program's tracked element
 * as a layout file would write it. */
static void test_wheel_passes(void)
{
    uint32_t pc = 0, ec = 0;
    const struct kui_cat_prop *props = kui_catalog_props(&pc);
    const struct kui_cat_element *els = kui_catalog(&ec);
    CHECK(pc == 66 && strcmp(props[65].name, "wheel-passes") == 0 &&
          props[65].type == KUI_CAT_BOOL && strcmp(props[65].fallback, "false") == 0,
          "the catalogue lists wheel-passes as the 66th property (%u)", pc);
    for (uint32_t i = 0; i < ec; i++)
        CHECK(kui_catalog_has(&els[i], 65) == kui_catalog_has(&els[i], KUI__P_TRACK),
              "%s: wheel-passes with track", els[i].name);
    CHECK(kui_catalog_has(kui_catalog_find("custom"), 65) &&
          !kui_catalog_has(kui_catalog_find("box"), 65), "custom has it, box doesn't");
    uint32_t hc = 0;
    const struct kui_cat_hint *hints = kui_catalog_hints(&hc);
    CHECK(hc == pc && hints[65].group == KUI_CAT_G_BEHAVIOUR &&
          hints[65].editor == KUI_CAT_ED_TOGGLE, "a behaviour toggle for a designer");

    /* the inspector, on a C program's grip with and without the flag */
    for (int passes = 0; passes <= 1; passes++) {
        static const struct kui_painter none = { 0 };
        kui_ui *ui = new_ui();
        kui_set_inspect(ui, true);
        kui_begin(ui, 200, 100);
        kui_custom(ui, KUI_KEY("grip"), .width = KUI_FIXED(40), .height = KUI_FIXED(20),
                   .painter = &none, .msg = 7,
                   .flags = KUI_TRACK | (passes ? KUI_WHEEL_PASSES : 0));
        CHECK(kui_end(ui) == 0, "grip frame");
        char *text = NULL;
        size_t length = 0;
        CHECK(kui_inspect(ui, kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                           kui_key("grip")), &text, &length) == 0 &&
              text != NULL, "inspect the grip");
        if (text != NULL) {
            CHECK(strstr(text, "\ntrack = true\n") != NULL &&
                  strstr(text, passes ? "\nwheel-passes = true\n"
                                      : "\nwheel-passes = false\n") != NULL,
                  "the inspector says wheel-passes %d:\n%s", passes, text);
            free(text);
        }
        kui_destroy(ui);
    }

    /* where there is no track there is no wheel-passes: a file, kui_element */
    REFUSED(HEAD "<box wheel-passes=\"true\"/></kui-layout>", 2, "no property");
    REFUSED(HEAD "<button msg=\"m\" wheel-passes=\"true\">B</button></kui-layout>", 2,
            "no property");
    kui_ui *ui = new_ui();
    char why[160];
    kui_begin(ui, 60, 20);
    struct kui_attr no[] = { { "wheel-passes", "true" } };
    CHECK(kui_element(ui, "box", no, 1, 0, NULL, why, sizeof why) == -EINVAL &&
          strstr(why, "no property") != NULL, "kui_element: a box has no wheel: %s", why);
    kui_end(ui);
    kui_destroy(ui);
}

/* K532: an element's pointer shape in a file (the 64th property, after
 * the part-only ones): read, saved back byte for byte, shown over the
 * element; an unknown shape refused; and kui_catalog_has answers as the
 * 1.0 mask does for every element and property. */
static void test_cursor_in_files(void)
{
    static const char body[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<kui-layout version=\"1\">\n"
        "  <row key=\"r\">\n"
        "    <button key=\"grip\" msg=\"m\" cursor=\"resize-lr\">Grip</button>\n"
        "    <button key=\"plain\" msg=\"m\">Plain</button>\n"
        "  </row>\n"
        "</kui-layout>\n";
    kui_layout *l = NULL;
    struct kui_layout_error e;
    int r = kui_layout_load(body, strlen(body), &l, &e);
    CHECK(r == 0, "load: %d, line %u: %s", r, e.line, e.message);
    if (r != 0)
        return;
    char *saved = NULL;
    size_t saved_len = 0;
    CHECK(kui_layout_save(l, &saved, &saved_len) == 0 && saved_len == strlen(body) &&
          memcmp(saved, body, saved_len) == 0, "saved again: %.*s", (int)saved_len,
          saved != NULL ? saved : "");
    free(saved);
    static const struct kui_layout_msg msgs[] = { { "m", 5 } };
    struct kui_layout_binding b = { .size = sizeof b, .msgs = msgs, .msg_count = 1 };
    kui_ui *ui = new_ui();
    kui_begin(ui, 300, 100);
    CHECK(kui_layout_view(ui, l, &b) == 0, "view");
    CHECK(kui_end(ui) == 0, "end");
    kui_id row = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("r"));
    struct gfx_rect grip = { 0 }, plain = { 0 };
    CHECK(kui_rect_of(ui, kui_child_id(row, kui_key("grip")), &grip) &&
          kui_rect_of(ui, kui_child_id(row, kui_key("plain")), &plain), "both buttons");
    struct kui_event m = { .size = sizeof m, .kind = KUI_EV_POINTER_MOVE, .x = grip.x + 5,
                           .y = grip.y + 5 };
    kui_event(ui, &m);
    CHECK(kui_cursor(ui) == KUI_CURSOR_RESIZE_LR, "over the grip: %d", (int)kui_cursor(ui));
    m.x = plain.x + 5;
    m.y = plain.y + 5;
    kui_event(ui, &m);
    CHECK(kui_cursor(ui) == KUI_CURSOR_ARROW, "over the plain button");
    kui_destroy(ui);
    kui_layout_free(l);

    static const char bad[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<kui-layout version=\"1\">\n"
        "  <box cursor=\"sideways\"/>\n"
        "</kui-layout>\n";
    CHECK(kui_layout_load(bad, strlen(bad), &l, &e) == -EINVAL && l == NULL,
          "an unknown shape is refused");

    uint32_t pc = 0, ec = 0;
    const struct kui_cat_prop *props = kui_catalog_props(&pc);
    const struct kui_cat_element *els = kui_catalog(&ec);
    uint32_t cursor = pc;
    for (uint32_t i = 0; i < pc; i++)
        if (strcmp(props[i].name, "cursor") == 0)
            cursor = i;
    CHECK(cursor == 63, "cursor is the 1.0 mask's last property (%u of %u)", cursor, pc);
    for (uint32_t i = 0; i < ec; i++) {
        for (uint32_t p = 0; p < pc && p < 64; p++)
            CHECK(kui_catalog_has(&els[i], p) == (((els[i].props >> p) & 1) != 0),
                  "%s, %s: the call and the mask agree", els[i].name, props[p].name);
        /* past the mask: content-colors goes with a colour property */
        uint64_t colours = (1ull << KUI__P_BACKGROUND) | (1ull << KUI__P_BORDER) |
                           (1ull << KUI__P_COLOR);
        CHECK(kui_catalog_has(&els[i], KUI__P_CONTENT_COLORS) == ((els[i].props & colours) != 0),
              "%s: content-colors with its colours", els[i].name);
        CHECK(!kui_catalog_has(&els[i], pc) && !kui_catalog_has(&els[i], UINT32_MAX),
              "%s: past the catalogue", els[i].name);
    }
    CHECK(!kui_catalog_has(NULL, 0), "no element");
    const struct kui_cat_element *button = kui_catalog_find("button");
    CHECK(kui_catalog_has(button, cursor), "a button takes a cursor");
}


/* TK8a: what elements really send is what the catalogue lists. Each input
 * element a file may hold, alone in a column with a msg, is pressed (as
 * the program would, kui_act) and its message's what looked up in the
 * catalogue's list for it. Elements that need a parent of their own (a
 * tab in tabs, ...) or have no press are counted apart. */
static void test_messages_listed(void)
{
    uint32_t ec;
    const struct kui_cat_element *els = kui_catalog(&ec);
    static const struct kui_layout_msg msgs[] = { { "go", 9 } };
    struct kui_layout_binding b = { .size = sizeof b, .msgs = msgs, .msg_count = 1 };
    uint32_t pressed = 0, alone = 0;
    for (uint32_t i = 0; i < ec; i++) {
        const struct kui_cat_element *e = &els[i];
        if (!(e->flags & KUI_CAT_IN_FILES) || !(e->flags & KUI_CAT_INPUT) || e->message == NULL ||
            !(e->props & (1ull << KUI__P_MSG)))
            continue;
        char body[512];
        snprintf(body, sizeof body,
                 "<kui-layout version=\"1\">\n<column>\n<%s key=\"x\" msg=\"go\">%s</%s>\n"
                 "</column>\n</kui-layout>\n", e->name,
                 e->content == KUI_CAT_LABEL ? "A" : "", e->name);
        kui_layout *l = NULL;
        struct kui_layout_error err;
        if (kui_layout_load(body, strlen(body), &l, &err) != 0) {
            alone++;                    /* needs its own parent */
            continue;
        }
        kui_ui *ui = new_ui();
        kui_begin(ui, 300, 200);
        int r = kui_layout_view(ui, l, &b);
        kui_end(ui);
        kui_id id = 0;
        for (uint32_t n = 0; n < ui->node_count; n++)
            if (ui->nodes[n].kind == e->kind && ui->nodes[n].part == NULL)
                id = ui->nodes[n].id;
        struct kui_msg m;
        if (r == 0 && id != 0 && kui_act(ui, id, KUI_ACT_PRESS, KUI_SOURCE_PROGRAM, 0) == 0 &&
            kui_message(ui, &m)) {
            pressed++;
            uint32_t n;
            const struct kui_cat_message *listed = kui_catalog_messages(e->name, &n);
            bool found = false;
            for (uint32_t k = 0; k < n; k++)
                found |= listed[k].what == m.what;
            CHECK(found, "%s sent what %u, which the catalogue doesn't list", e->name, m.what);
            CHECK(m.msg == 9, "%s sent msg %u", e->name, m.msg);
        } else {
            alone++;
        }
        kui_destroy(ui);
        kui_layout_free(l);
    }
    CHECK(pressed >= 12, "only %u elements pressed (%u not alone)", pressed, alone);
    if (getenv("KUI_LAYOUT_VERBOSE") != NULL)
        printf("messages: %u elements pressed, %u need more around them\n", pressed, alone);
}

static void test_refusals(void)
{
    REFUSED("", 0, "empty");
    REFUSED("\xff", 1, "not UTF-8");
    REFUSED(HEAD "<text>\xC0\x80</text></kui-layout>", 2, "not UTF-8");
    REFUSED(HEAD "<text>\xED\xA0\x80</text></kui-layout>", 2, "not UTF-8");
    REFUSED(HEAD "<text>\x01</text></kui-layout>", 2, "XML doesn't allow");
    REFUSED(HEAD "<text>&#0;</text></kui-layout>", 2, "XML doesn't allow");
    REFUSED(HEAD "<text>&#xD800;</text></kui-layout>", 2, "XML doesn't allow");
    REFUSED(HEAD "<text>&#x110000;</text></kui-layout>", 2, "XML doesn't allow");
    REFUSED(HEAD "<text>&#x12345678;</text></kui-layout>", 2, "out of range");
    REFUSED(HEAD "<text>&foo;</text></kui-layout>", 2, "unknown entity");
    REFUSED(HEAD "<text>&amp</text></kui-layout>", 2, "unknown entity");
    REFUSED("<!DOCTYPE x [<!ENTITY a \"b\">]>" HEAD "</kui-layout>", 1, "DOCTYPE");
    REFUSED(HEAD "<text><![CDATA[x]]></text></kui-layout>", 2, "CDATA");
    REFUSED(HEAD "<?php x?></kui-layout>", 2, "processing instructions");
    REFUSED("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?>" HEAD "</kui-layout>", 1, "UTF-8");
    REFUSED("<?xml version=\"1.0\"" HEAD "</kui-layout>", 1, "?>");
    REFUSED(HEAD "<!-- a -- b --></kui-layout>", 2, "'--'");
    REFUSED(HEAD "<!-- open", 2, "-->");
    REFUSED(HEAD "<a:b/></kui-layout>", 2, "namespaces");
    REFUSED(HEAD "<row gap=\"1\" gap=\"2\"/></kui-layout>", 2, "twice");
    REFUSED(HEAD "<row gap=1/></kui-layout>", 2, "quotes");
    REFUSED(HEAD "<row gap=\"1\"key=\"a\"/></kui-layout>", 2, "space");
    REFUSED(HEAD "<row gap=\"<\"/></kui-layout>", 2, "'<'");
    REFUSED(HEAD "<row></column></kui-layout>", 2, "doesn't match");
    REFUSED(HEAD "<row>", 2, "never closed");
    REFUSED(HEAD "</kui-layout></kui-layout>", 2, "nothing open");
    REFUSED(HEAD "</kui-layout><row/>", 2, "second root");
    REFUSED(HEAD "</kui-layout>text", 2, "outside the root");
    REFUSED(HEAD "<text>]]></text></kui-layout>", 2, "]]>");
    REFUSED(HEAD "<row>hi<text/></row></kui-layout>", 2, "mixed");
    REFUSED(HEAD "<row><text/>hi</row></kui-layout>", 2, "mixed");
    REFUSED("<layout version=\"1\"/>", 1, "<kui-layout>");
    REFUSED("<kui-layout/>", 1, "version=\"1\"");
    REFUSED("<kui-layout version=\"2\"/>", 1, "version 1");
    REFUSED("<kui-layout version=\"1\" name=\"x\"/>", 1, "no property");
    REFUSED(HEAD "\n<bogus/>\n</kui-layout>", 3, "no such element");
    REFUSED(HEAD "<button colour=\"red\"/></kui-layout>", 2, "has no property \"colour\"");
    REFUSED(HEAD "<row text=\"x\"/></kui-layout>", 2, "has no property \"text\"");
    REFUSED(HEAD "<password template=\"t\"/></kui-layout>", 2, "has no property");
    REFUSED(HEAD "<row>words</row></kui-layout>", 2, "holds no text");
    REFUSED(HEAD "<button><text/></button></kui-layout>", 2, "can't hold elements");
    REFUSED(HEAD "<button text=\"a\">b</button></kui-layout>", 2, "given twice");
    REFUSED(HEAD "<row gap=\"-1\"/></kui-layout>", 2, "whole number");
    REFUSED(HEAD "<row gap=\"65536\"/></kui-layout>", 2, "whole number");
    REFUSED(HEAD "<row gap=\"1x\"/></kui-layout>", 2, "whole number");
    REFUSED(HEAD "<slider value=\"9999999999999\"/></kui-layout>", 2, "whole number");
    REFUSED(HEAD "<checkbox checked=\"yes\"/></kui-layout>", 2, "true or false");
    REFUSED(HEAD "<row width=\"wide\"/></kui-layout>", 2, "auto, *");
    REFUSED(HEAD "<row width=\"-3*\"/></kui-layout>", 2, "auto, *");
    REFUSED(HEAD "<row pad=\"1,2,3\"/></kui-layout>", 2, "L,T,R,B");
    REFUSED(HEAD "<row pad=\"1,,2,3\"/></kui-layout>", 2, "L,T,R,B");
    REFUSED(HEAD "<row background=\"#12345\"/></kui-layout>", 2, "colour token");
    REFUSED(HEAD "<button shortcut=\"Ctrl+\"/></kui-layout>", 2, "keys such as");
    REFUSED(HEAD "<button shortcut=\"q\"/></kui-layout>", 2, "keys such as");
    REFUSED(HEAD "<button shortcut=\"Ctrl+Ctrl+Q\"/></kui-layout>", 2, "keys such as");
    REFUSED(HEAD "<button shortcut=\"Hyper+Q\"/></kui-layout>", 2, "keys such as");
    REFUSED(HEAD "<button shortcut=\"Ctrl+Tab\"/></kui-layout>", 2, "keys such as");
    REFUSED(HEAD "<row multi=\"true\"/></kui-layout>", 2, "no property");
    REFUSED(HEAD "<row track=\"true\"/></kui-layout>", 2, "no property");
    REFUSED(HEAD "<row background=\"blue\"/></kui-layout>", 2, "colour token");
    REFUSED(HEAD "<button variant=\"huge\"/></kui-layout>", 2, "one of");
    REFUSED(HEAD "<button key=\"a b\"/></kui-layout>", 2, "a name is");
    REFUSED(HEAD "<button msg=\"\"/></kui-layout>", 2, "a name is");
    REFUSED(HEAD "<text>{bad name}</text></kui-layout>", 2, "a binding is");
    REFUSED(HEAD "<text>{x</text></kui-layout>", 2, "a binding is");
    REFUSED(HEAD "<row background=\"{x}\"/></kui-layout>", 2, "colour token");
    REFUSED(HEAD "<image/></kui-layout>", 2, "slot");
    REFUSED(HEAD "<list/></kui-layout>", 2, "slot");
    REFUSED(HEAD "<editor/></kui-layout>", 2, "slot");
    REFUSED(HEAD "<slot/></kui-layout>", 2, "needs a key");
    REFUSED(HEAD "<row/><row/></kui-layout>", 2, "a second view");
    REFUSED(HEAD "<row><text key=\"a\"/>\n<text key=\"a\"/></row></kui-layout>", 3,
            "two siblings");
    REFUSED(HEAD "<row><menu anchor=\"later\"/><text key=\"later\"/></row></kui-layout>", 2,
            "no element before it");
    REFUSED(HEAD "<button template=\"none-such\"/></kui-layout>", 2, "defines none");
    REFUSED(HEAD "<row><set background=\"accent\"/></row></kui-layout>", 2, "<class>");
    REFUSED(HEAD "<row><class name=\"c\"/></row></kui-layout>", 2, "top of the file");
    REFUSED(HEAD "<class/></kui-layout>", 2, "needs a name");
    REFUSED(HEAD "<class name=\"a b\"/></kui-layout>", 2, "letters");
    REFUSED(HEAD "<class name=\"c\"/><class name=\"c\"/></kui-layout>", 2, "a second class");
    REFUSED(HEAD "<class name=\"c\"><row/></class></kui-layout>", 2, "only <set>");
    REFUSED(HEAD "<class name=\"c\"><set/></class></kui-layout>", 2, "sets nothing");
    REFUSED(HEAD "<class name=\"c\"><set when=\"sad\" color=\"text\"/></class></kui-layout>", 2,
            "any of");
    REFUSED(HEAD "<class name=\"c\"><set colour=\"text\"/></class></kui-layout>", 2,
            "no property");
    REFUSED(HEAD "<class name=\"c\"><set radius=\"999\"/></class></kui-layout>", 2,
            "not a value");
    REFUSED(HEAD "<class name=\"c\"><set color=\"alpha(text, 256)\"/></class></kui-layout>", 2,
            "not a value");
    REFUSED(HEAD "<class name=\"c\"><set color=\"mix(text, nope, 3)\"/></class></kui-layout>", 2,
            "not a value");
    REFUSED(HEAD "<class name=\"c\"><set color=\"#00000000\"/></class></kui-layout>", 2,
            "not a value");
    REFUSED(HEAD "<class name=\"c\"><set visible=\"1\"/></class></kui-layout>", 2,
            "not a value");
    REFUSED(HEAD "<template name=\"t\"/></kui-layout>", 2, "one part");
    REFUSED(HEAD "<template name=\"t\"><row/><row/></template></kui-layout>", 2, "one part");
    REFUSED(HEAD "<template name=\"t\"><set color=\"text\"/></template></kui-layout>", 2,
            "belongs in a part");
    REFUSED(HEAD "<template name=\"t\"><button/></template></kui-layout>", 2,
            "can't be a template's part");
    REFUSED(HEAD "<template name=\"t\"><row key=\"k\"/></template></kui-layout>", 2,
            "no property");
    REFUSED(HEAD "<template name=\"t\"><text>{x}</text></template></kui-layout>", 2,
            "can't be bound");
    REFUSED(HEAD "<template name=\"t\"><text source=\"label\">x</text></template></kui-layout>",
            2, "text and source");
    REFUSED(HEAD "<template name=\"t\">\n<text><box/></text></template></kui-layout>", 3,
            "can't hold one");
    REFUSED(HEAD "<template name=\"t\"><text>0123456789012345678901234567890123456789012345678901234567890123</text></template></kui-layout>",
            2, "63 bytes");
    REFUSED(HEAD "<template name=\"t\"><row/></template><template name=\"t\"><row/></template>"
            "</kui-layout>", 2, "a second template");
    REFUSED(HEAD "<template name=\"t\"><row bind=\"key\"/></template></kui-layout>", 2, "any of");

    /* found by the independent review (each passed before its fix) */
    REFUSED("<?xml <<<&&& ?><kui-layout version=\"1\"/>", 1, "markup inside");
    REFUSED(HEAD "<dialog title=\"T\"><text key=\"kui-title\">x</text></dialog></kui-layout>",
            2, "the toolkit's");
    REFUSED(HEAD "<column key=\"a\"><row><menu key=\"a\"><menu-item>x</menu-item></menu></row>"
            "</column></kui-layout>", 2, "two siblings");
    REFUSED(HEAD "<template name=\"t\"><row text=\"hi\"/></template></kui-layout>", 2,
            "no property");
    REFUSED(HEAD "<template name=\"t\"><text count=\"5\"/></template></kui-layout>", 2,
            "no property");
    {
        char groups[2048];
        size_t n = (size_t)snprintf(groups, sizeof groups, HEAD);
        for (int i = 0; i < 29; i++)
            n += (size_t)snprintf(groups + n, sizeof groups - n, "<group>");
        n += (size_t)snprintf(groups + n, sizeof groups - n, "<text/>");
        for (int i = 0; i < 29; i++)
            n += (size_t)snprintf(groups + n, sizeof groups - n, "</group>");
        n += (size_t)snprintf(groups + n, sizeof groups - n, "</kui-layout>");
        refused(groups, n, -E2BIG, 0, "toolkit's 56 levels");
        /* 28 groups (56 levels) load and describe without an error */
        n = (size_t)snprintf(groups, sizeof groups, HEAD);
        for (int i = 0; i < 28; i++)
            n += (size_t)snprintf(groups + n, sizeof groups - n, "<group>");
        n += (size_t)snprintf(groups + n, sizeof groups - n, "<text/>");
        for (int i = 0; i < 28; i++)
            n += (size_t)snprintf(groups + n, sizeof groups - n, "</group>");
        n += (size_t)snprintf(groups + n, sizeof groups - n, "</kui-layout>");
        kui_layout *l = NULL;
        CHECK(kui_layout_load(groups, n, &l, NULL) == 0, "28 groups");
        kui_ui *ui = new_ui();
        kui_begin(ui, 400, 300);
        CHECK(l != NULL && kui_layout_view(ui, l, NULL) == 0, "28 groups described");
        CHECK(kui_end(ui) == 0, "28 groups: kui_end");
        kui_destroy(ui);
        kui_layout_free(l);
        /* 17 pop-ups: more than kui shows */
        n = (size_t)snprintf(groups, sizeof groups, HEAD "<column>");
        for (int i = 0; i < 17; i++)
            n += (size_t)snprintf(groups + n, sizeof groups - n, "<layer key=\"l%d\"/>", i);
        n += (size_t)snprintf(groups + n, sizeof groups - n, "</column></kui-layout>");
        refused(groups, n, -E2BIG, 0, "pop-ups");
        /* a bound text where content can't go is saved as an attribute */
        static const char ex[] = HEAD "<expander text=\"{t}\" open=\"true\"><text>a</text>"
                                 "</expander></kui-layout>";
        char *one = NULL, *two = NULL;
        size_t n1 = 0, n2 = 0;
        kui_layout *a = NULL, *b = NULL;
        CHECK(kui_layout_load(ex, sizeof ex - 1, &a, NULL) == 0 &&
              kui_layout_save(a, &one, &n1) == 0 && kui_layout_load(one, n1, &b, NULL) == 0 &&
              kui_layout_save(b, &two, &n2) == 0 && n1 == n2 && memcmp(one, two, n1) == 0 &&
              strstr(one, "text=\"{t}\"") != NULL, "a bound expander label:\n%s", one);
        free(one);
        free(two);
        kui_layout_free(a);
        kui_layout_free(b);
    }

    /* limits */
    {
        /* nesting deeper than the view allows */
        char deep[4096];
        size_t n = (size_t)snprintf(deep, sizeof deep, HEAD);
        for (int i = 0; i < 49; i++)
            n += (size_t)snprintf(deep + n, sizeof deep - n, "<column>");
        for (int i = 0; i < 49; i++)
            n += (size_t)snprintf(deep + n, sizeof deep - n, "</column>");
        n += (size_t)snprintf(deep + n, sizeof deep - n, "</kui-layout>");
        refused(deep, n, -E2BIG, 0, "deeper than");
        /* more elements than a file may hold */
        size_t cap = 8200 * 8 + 64;
        char *many = malloc(cap);
        n = (size_t)snprintf(many, cap, HEAD "<column>");
        for (int i = 0; i < 8192; i++)
            n += (size_t)snprintf(many + n, cap - n, "<box/>");
        n += (size_t)snprintf(many + n, cap - n, "</column></kui-layout>");
        refused(many, n, -E2BIG, 0, "8192");
        free(many);
        /* larger than 1 MiB */
        size_t big = KUI_LAYOUT_FILE_MAX + 1;
        char *huge = malloc(big);
        memset(huge, ' ', big);
        memcpy(huge, "<kui-layout version=\"1\"/>", 25);
        refused(huge, big, -E2BIG, 0, "1 MiB");
        free(huge);
        /* a value past 4096 bytes */
        char *wide = malloc(8192);
        n = (size_t)snprintf(wide, 8192, HEAD "<text text=\"");
        memset(wide + n, 'a', 4097);
        n += 4097;
        n += (size_t)snprintf(wide + n, 8192 - n, "\"/></kui-layout>");
        refused(wide, n, -E2BIG, 2, "4096");
        free(wide);
        /* more message names than a layout keeps */
        size_t mcap = 300 * 40;
        char *msgs = malloc(mcap);
        n = (size_t)snprintf(msgs, mcap, HEAD "<column>");
        for (int i = 0; i < 257; i++)
            n += (size_t)snprintf(msgs + n, mcap - n, "<button msg=\"m%d\"/>", i);
        n += (size_t)snprintf(msgs + n, mcap - n, "</column></kui-layout>");
        refused(msgs, n, -E2BIG, 2, "message names");
        free(msgs);
        /* every prefix of a good file is refused cleanly (never a crash) */
        size_t full = strlen(every_body);
        for (size_t cut = 0; cut < full; cut += 7) {
            kui_layout *l = NULL;
            int r = kui_layout_load(every_body, cut, &l, NULL);
            CHECK(r < 0 && l == NULL, "a file cut at %zu loaded", cut);
        }
    }
    /* what is accepted: a BOM, the declaration, CR LF, single quotes,
     * comments, entities, attribute white space */
    {
        static const char good[] =
            "\xEF\xBB\xBF<?xml version='1.0' encoding='utf-8'?>\r\n<!-- hi -->\r\n"
            "<kui-layout version='1'>\r\n  <text key = 'a'  text='x&#10;y&#9;z\r\nw'/>\r\n"
            "</kui-layout>\r\n<!-- after -->\r\n";
        kui_layout *l = NULL;
        struct kui_layout_error e;
        int r = kui_layout_load(good, sizeof good - 1, &l, &e);
        CHECK(r == 0, "the good file: line %u: %s", e.line, e.message);
        char *out = NULL;
        size_t n = 0;
        CHECK(r != 0 || (kui_layout_save(l, &out, &n) == 0 &&
                         strstr(out, "<text key=\"a\">x\ny\tz w</text>") != NULL),
              "the good file saved:\n%s", out != NULL ? out : "");
        free(out);
        kui_layout_free(l);
    }
    CHECK(kui_layout_load(NULL, 0, NULL, NULL) == -EINVAL, "no out");
    kui_layout_free(NULL);
    char *out = NULL;
    CHECK(kui_layout_save(NULL, &out, NULL) == -EINVAL && kui_template_save(NULL, &out, NULL) ==
          -EINVAL, "NULLs");
}

static bool read_theme(const char *path, struct kui_theme *t)
{
    size_t n;
    char *text = read_file(path, &n);
    struct kui_theme_error e;
    bool ok = text != NULL && kui_theme_parse(text, n, NULL, t, &e) == 0;
    free(text);
    if (!ok)
        fprintf(stderr, "can't read the theme %s\n", path);
    return ok;
}

/* The fuzzer's first inputs: good files from here, so they keep up. */
static int write_seeds(const char *dir)
{
    char path[512];
    int bad = 0;
    struct { const char *name; const char *text; size_t length; } files[] = {
        { "counter", counter_layout_xml, sizeof counter_layout_xml - 1 },
        { "every", every_body, strlen(every_body) },
    };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, files[i].name);
        FILE *f = fopen(path, "wb");
        bad |= f == NULL || fwrite(files[i].text, 1, files[i].length, f) != files[i].length;
        if (f != NULL)
            fclose(f);
    }
    for (uint32_t kind = 1; kind < KUI_KIND_COUNT; kind++) {
        const struct kui_template *t = kui_template_builtin((enum kui_kind)kind, 0);
        char *text = NULL;
        size_t length = 0;
        if (t == NULL || kui_template_save(t, &text, &length) != 0)
            continue;
        snprintf(path, sizeof path, "%s/template-%u", dir, kind);
        FILE *f = fopen(path, "wb");
        bad |= f == NULL || fwrite(text, 1, length, f) != length;
        if (f != NULL)
            fclose(f);
        free(text);
    }
    return bad ? 2 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--seeds") == 0)
        return write_seeds(argv[2]);
    if (argc == 3 && strcmp(argv[1], "--catalog-doc") == 0) {
        FILE *f = fopen(argv[2], "w");
        if (f == NULL)
            return 2;
        catalog_doc(f);
        return fclose(f) == 0 ? 0 : 2;
    }
    if (argc != 4) {
        fprintf(stderr, "usage: kui_layout_test FONTS.kfp DARK.theme CATALOG.md\n"
                        "       kui_layout_test --catalog-doc OUT.md\n");
        return 2;
    }
    struct kui_theme dark;
    if (!kui_host_fonts(argv[1]) || !read_theme(argv[2], &dark))
        return 2;
    test_catalogue(argv[3]);
    test_counter(&dark);
    test_preview(&dark);
    test_elements(&dark);
    test_builtin_templates();
    test_every(&dark);
    test_refusals();
    test_install_all_or_nothing();
    test_install_many();
    test_person_only();
    test_content_colors();
    test_wheel_passes();
    test_cursor_in_files();
    test_messages_listed();
    if (failures != 0) {
        fprintf(stderr, "kui_layout_test: %d checks failed\n", failures);
        return 1;
    }
    uint32_t ec, pc;
    kui_catalog(&ec);
    kui_catalog_props(&pc);
    printf("kui layout files and catalogue: all checks passed (%u elements, %u properties, "
           "%u built-in templates round-tripped, %u bad files refused)\n", ec, pc,
           templates_checked, refusals_checked);
    return 0;
}
