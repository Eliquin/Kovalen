/*
 * fuzz_kui_element.c - kui_element and kui_element_close (user/kui/
 * layoutfile.c; kui.h "elements by name") under the fuzzer (tools/fuzz/
 * kui/fuzz.mk). They are what a binding (the Lua runner, TK6; later C#)
 * calls with whatever a script gives: element and property names, values,
 * message numbers, opens and closes in any order. Every call must either
 * describe an element or be refused cleanly.
 *
 * The input is a program: each step picks a call from its bytes - an
 * element (a catalogue name, or bytes of the input as a name), up to 70
 * attributes (the element's own properties, others, or the input's bytes;
 * values from a short list or the input), a message number - or a close,
 * a restart, or the end of the frame. Besides the sanitizers, it traps
 * when:
 *   - a refused call adds a node, changes the open depth, or gives no
 *     reason (or one that isn't a NUL-ended string);
 *   - an accepted call's answer isn't LEAF, OPEN or SHUT, or OPEN doesn't
 *     raise the depth by one, or its id isn't the node it added;
 *   - a close succeeds with nothing open, or fails with something open;
 *   - kui_end succeeds with an element still open;
 *   - the same input gives a different meaning tree the second time.
 * Each frame is drawn, which must be clean. Runs from the repository's top
 * folder (it reads res/fonts).
 */
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kui/kui.h"
#include "kui/internal.h"

bool kui_host_fonts(const char *path);

#define STEPS_MAX  400
#define ATTRS_MAX  70                   /* past KUI_ELEMENT_ATTRS on purpose */

static uint32_t pixels[320 * 240];

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc;
    (void)argv;
    if (!kui_host_fonts("res/fonts/fonts.kfp")) {
        fprintf(stderr, "fuzz-kui-element: run from the top folder (res/fonts)\n");
        exit(2);
    }
    return 0;
}

struct input {
    const uint8_t *data;
    size_t size, at;
};

static uint8_t byte(struct input *in)
{
    return in->at < in->size ? in->data[in->at++] : 0;
}

static bool more(const struct input *in)
{
    return in->at < in->size;
}

/* A text from the input: up to `max` bytes, NUL-ended, in `buf`. */
static const char *bytes_text(struct input *in, char *buf, size_t max)
{
    size_t n = byte(in) % (max + 1);
    size_t i = 0;
    while (i < n && more(in)) {
        char c = (char)byte(in);
        buf[i++] = c == '\0' ? '?' : c;
    }
    buf[i] = '\0';
    return buf;
}

static const char *const values[] = {
    "", "0", "1", "-1", "12", "65535", "65536", "*", "2*", "true", "false", "yes",
    "8 4", "1 2 3 4", "1 2 3", "accent", "#FF0000", "#12345678", "title", "primary",
    "{count}", "{", "}", "x", "Hello", "\xE2\x86\x92", "\xFF\xFE", "9999999999999999999",
    "center", "start", "end", "fill", "2026-12-21", "check",
};

static void trap(const char *what)
{
    fprintf(stderr, "fuzz-kui-element: %s\n", what);
    abort();
}

/* One frame of the program. Returns false once the input is used up. */
static bool frame(kui_ui *ui, struct input *in)
{
    static char names[ATTRS_MAX][48], vals[ATTRS_MAX][96], ename[48];
    struct kui_attr attrs[ATTRS_MAX];
    uint32_t ecount, pcount;
    const struct kui_cat_element *cat = kui_catalog(&ecount);
    const struct kui_cat_prop *props = kui_catalog_props(&pcount);
    uint32_t opened = 0;

    kui_begin(ui, 320, 240);
    for (int step = 0; step < STEPS_MAX && more(in); step++) {
        uint8_t op = byte(in);
        if (op < 16) {                          /* close */
            uint32_t before = ui->node_count;
            int r = kui_element_close(ui);
            if (opened > 0 && r != 0)
                trap("a close failed with an element open");
            if (opened == 0 && r == 0)
                trap("a close succeeded with nothing open");
            if (ui->node_count != before)
                trap("a close added a node");
            if (r == 0)
                opened--;
            continue;
        }
        if (op < 18) {                          /* a failed view, started again */
            if (kui_restart(ui) != 0)
                trap("a restart in a frame failed");
            opened = 0;
            continue;
        }
        if (op < 20)                            /* end the frame here */
            break;
        /* an element */
        const char *element;
        const struct kui_cat_element *e = NULL;
        if (op < 40) {
            element = bytes_text(in, ename, sizeof ename - 1);
        } else {
            e = &cat[byte(in) % ecount];
            element = e->name;
        }
        uint32_t count = byte(in) % (op & 1 ? ATTRS_MAX : 8);
        for (uint32_t i = 0; i < count; i++) {
            uint8_t how = byte(in);
            if (how < 160 && e != NULL) {       /* one of the catalogue's */
                const struct kui_cat_prop *p = &props[byte(in) % pcount];
                snprintf(names[i], sizeof names[i], "%s", p->name);
            } else if (how < 200) {
                snprintf(names[i], sizeof names[i], "%s",
                         (const char *[]){ "key", "msg", "text", "anchor", "value", "count",
                                           "template", "classes" }[how % 8]);
            } else {
                bytes_text(in, names[i], sizeof names[i] - 1);
            }
            uint8_t v = byte(in);
            if (v < 200)
                snprintf(vals[i], sizeof vals[i], "%s", values[v % (sizeof values / sizeof *values)]);
            else
                bytes_text(in, vals[i], sizeof vals[i] - 1);
            attrs[i].name = byte(in) == 0xFF ? NULL : names[i];
            attrs[i].value = vals[i];
        }
        uint32_t msg = byte(in);
        msg = msg < 128 ? 0 : msg < 250 ? msg - 127 : 0xFFFFFFFFu - (msg & 3);
        char why[160];
        memset(why, 'Z', sizeof why);
        struct kui_element_out out = { 0 };
        uint32_t before = ui->node_count, depth = ui->element_depth;
        int r = kui_element(ui, element, count > 0 ? attrs : NULL, count, msg, &out, why,
                            sizeof why);
        if (r < 0) {
            if (ui->node_count != before || ui->element_depth != depth)
                trap("a refused element changed the tree");
            if (memchr(why, '\0', sizeof why) == NULL || (r == -EINVAL && why[0] == '\0'))
                trap("a refusal without a reason");
            continue;
        }
        if (r != KUI_ELEMENT_LEAF && r != KUI_ELEMENT_OPEN && r != KUI_ELEMENT_SHUT)
            trap("an answer that isn't LEAF, OPEN or SHUT");
        if (ui->node_count <= before && ui->error == 0)
            trap("an accepted element added no node");
        if (ui->node_count > before && out.id != ui->nodes[before].id)
            trap("the element's id isn't the node it added");
        if (r == KUI_ELEMENT_OPEN) {
            if (ui->element_depth != depth + 1)
                trap("an open didn't raise the depth");
            opened++;
        } else if (ui->element_depth != depth) {
            trap("a leaf changed the depth");
        }
    }
    int r = kui_end(ui);
    if (opened > 0 && r == 0)
        trap("kui_end succeeded with an element open");
    return more(in);
}

static size_t run(const uint8_t *data, size_t size, char *meaning, size_t meaning_size)
{
    kui_ui *ui = NULL;
    if (kui_create(NULL, &ui) != 0)
        trap("kui_create");
    struct gfx_surface s;
    if (!gfx_surface_init(&s, pixels, 320, 240, 320))
        trap("the surface");
    struct input in = { data, size, 0 };
    size_t used = 0;
    for (int f = 0; f < 4; f++) {
        bool go_on = frame(ui, &in);
        kui_paint(ui, &s, f == 0);
        if (!go_on)
            break;
    }
    used = kui_meaning(ui, meaning, meaning_size);
    kui_destroy(ui);
    return used;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static char first[16384], second[16384];
    size_t a = run(data, size, first, sizeof first);
    size_t b = run(data, size, second, sizeof second);
    if (a != b || memcmp(first, second, a < sizeof first ? a : sizeof first) != 0)
        trap("the same input gave another meaning tree");
    return 0;
}
