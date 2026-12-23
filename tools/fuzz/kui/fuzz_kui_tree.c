/*
 * fuzz_kui_tree.c - Kovalen UI's core under the fuzzer (tools/fuzz/kui/
 * fuzz.mk, target "tree"): the input is read as a program describing
 * frames - containers of every kind with any properties, text, buttons,
 * custom elements, closes in the wrong places, ids twice - mixed with
 * input events, actions and scale changes.
 *
 * Besides the sanitizers, it traps when:
 *   - kui_end returns anything but 0 or one of its documented errors;
 *   - painting only the damage gives other pixels than painting
 *     everything (after every frame, event and action) - the diff's
 *     promise;
 *   - kui_meaning's length differs between a NULL buffer and a real one,
 *     or its text isn't NUL-terminated where it says.
 * (Arithmetic that overflowed would be caught by UBSan.)
 * Scale changes may also turn the person's high contrast on or off (1.5:
 * forced colours, the always-shown ring), with literal colours in the
 * elements' properties, so the damage promise is checked there too.
 * 1.4: custom elements draw kui_scrollbar bars from the input's numbers
 * (any, to 2^63), and every message of the window is also given to a
 * copy of a bar (kui_scrollbar_pointer): its position must stay in range,
 * and a bar painted anywhere must touch nothing outside itself.
 * A frame is at most 512 elements, so a run stays fast.
 */
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "kui/kui.h"

bool kui_host_fonts(const char *path);

#define W 96
#define H 64

struct reader {
    const uint8_t *data;
    size_t size, at;
};

static uint8_t byte(struct reader *r)
{
    return r->at < r->size ? r->data[r->at++] : 0;
}

static void paint_box(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)scale;
    gfx_fill_rect(s, r, theme->color[KUI_C_ACCENT]);
    gfx_draw_line(s, r.x, r.y, r.x + r.w - 1, r.y + r.h - 1, theme->color[KUI_C_TEXT]);
}

static const struct kui_painter painter = { .paint = paint_box, .version = 1 };
/* TK4: a painter that draws by its state */
static void paint_by_state(void *user, struct gfx_surface *s, struct gfx_rect r,
                           const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    (void)scale;
    gfx_fill_rect(s, r, (state & KUI_ST_HOT) ? theme->color[KUI_C_ACCENT]
                        : (state & KUI_ST_PRESSED) ? 0xFF00FF00u : 0xFF202020u);
}
static const struct kui_painter state_painter = { .paint_state = paint_by_state };

/* 1.4: scroll bars in custom elements, each its own numbers and painter
 * (the version follows the numbers, so the diff redraws them). */
#define FUZZ_BARS 8
static struct kui_scrollbar bars[FUZZ_BARS];
static struct kui_painter bar_painters[FUZZ_BARS];
static uint32_t bar_count;

static void paint_bar(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale)
{
    const struct kui_scrollbar *sb = user;
    gfx_fill_rect(s, r, theme->color[KUI_C_CARD]);
    kui_scrollbar_paint(s, sb, r.x, r.y, theme, scale);
}

static int64_t wild(struct reader *r)
{
    uint8_t how = byte(r);
    switch (how % 4) {
    case 0: return (int64_t)(int8_t)byte(r);
    case 1: return (int64_t)((uint64_t)byte(r) << (byte(r) % 56));
    case 2: return INT64_MAX - byte(r);
    default: return INT64_MIN + byte(r);
    }
}

static void read_bar(struct reader *r, struct kui_scrollbar *sb)
{
    memset(sb, 0, sizeof *sb);
    sb->size = (byte(r) & 7) == 0 ? 4 : sizeof *sb;     /* sometimes a wrong size */
    sb->rect = gfx_rect_make((int8_t)byte(r), (int8_t)byte(r), byte(r) % 40, byte(r) % 90);
    sb->across = byte(r) & 1;
    sb->total = wild(r);
    sb->visible = wild(r);
    sb->position = wild(r);
    sb->page = wild(r);
    sb->hot = byte(r) % 5;                                  /* 4: out of range */
    sb->dragging = byte(r) & 1;
    sb->grab = (int32_t)(int16_t)(byte(r) << 8 | byte(r));
}

/* A bar's version: its numbers, so a changed bar is drawn again. */
static uint64_t bar_version(const struct kui_scrollbar *sb)
{
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t *p = (const uint8_t *)sb;
    for (size_t i = 0; i < sizeof *sb; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

/* Any bar, anywhere: nothing outside it changes, and the position the
 * pointer leaves is in range. */
static void check_bar(struct reader *r)
{
    static uint32_t pixels[32 * 32];
    struct gfx_surface s;
    gfx_surface_init(&s, pixels, 32, 32, 32);
    memset(pixels, 0x5A, sizeof pixels);
    struct kui_scrollbar sb;
    read_bar(r, &sb);
    int32_t dx = (int8_t)byte(r), dy = (int8_t)byte(r);
    kui_scrollbar_paint(&s, &sb, dx, dy, NULL, 100 + byte(r) % 4 * 100);
    struct gfx_rect at = gfx_rect_make(sb.rect.x + dx, sb.rect.y + dy, sb.rect.w, sb.rect.h);
    for (int32_t y = 0; y < 32; y++)
        for (int32_t x = 0; x < 32; x++)
            if (!gfx_rect_contains(at, x, y) && pixels[y * 32 + x] != 0x5A5A5A5Au)
                abort();
    struct kui_msg m = { .size = sizeof m, .what = KUI_WHAT_HOVER + byte(r) % 6,
                         .button = byte(r) % 4 };
    int32_t x = (int32_t)(int16_t)(byte(r) << 8 | byte(r));
    int32_t y = (int32_t)(int16_t)(byte(r) << 8 | byte(r));
    uint32_t did = kui_scrollbar_pointer(&sb, &m, x, y, 100);
    if (did & KUI_SCROLLBAR_MOVED) {
        int64_t total = sb.total > 0 ? sb.total : 0;
        int64_t visible = sb.visible < 0 ? 0 : sb.visible > total ? total : sb.visible;
        if (sb.position < 0 || sb.position > total - visible)
            abort();
    }
}

/* A small picture for images and icon buttons (premultiplied pixels). */
static uint32_t picture_pixels[5 * 3] = {
    0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0x80800000u, 0x00000000u,
    0xFFFFFFFFu, 0x40404040u, 0xFF000000u, 0xFF123456u, 0x80008000u,
    0x00000000u, 0xFFFFFF00u, 0xFF00FFFFu, 0xFFFF00FFu, 0x20202020u,
};
static struct gfx_surface picture;

/* A clipboard: what was last put, and a long line with a newline in it. */
static const char clip_start[] = "pasted\ntext that is longer than most fields allow......";
static char clip_text[600];
static size_t clip_size;

static long clip_get(void *user, char *buffer, size_t size)
{
    (void)user;
    size_t n = clip_size < size ? clip_size : size;
    memcpy(buffer, clip_text, n);
    return (long)n;
}

static int clip_put(void *user, const char *text, size_t length)
{
    (void)user;
    clip_size = length < sizeof clip_text ? length : sizeof clip_text;
    memcpy(clip_text, text, clip_size);
    return 0;
}

/* Styles for the controls: three good setters and a bad one. */
static const struct kui_setter fuzz_setters[] = {
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_GOOD),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 6),
    KUI_SET(0, 0, KUI_PR_FONT, KUI_V_FONT, KUI_FONT_COUNT),
};
static const struct kui_setter fuzz_face[] = {
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_DANGER),
};
static const struct kui_part fuzz_parts[] = {
    { .kind = KUI_ROW, .depth = 0, .flags = KUI_PART_RING, .bind = KUI_PROP_BIT(KUI_PR_BACKGROUND),
      .props = { .size = sizeof(struct kui_props), .pad = { 3, 3, 3, 3 } },
      .setters = fuzz_face, .setter_count = 1 },
    { .kind = KUI_MARK, .depth = 1,
      .props = { .size = sizeof(struct kui_props), .width = { KUI_SIZE_FIXED, 12 },
                 .height = { KUI_SIZE_FIXED, 12 }, .mark = KUI_MARK_CROSS } },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .props = { .size = sizeof(struct kui_props) } },
};
static const struct kui_template fuzz_template = {
    .size = sizeof(struct kui_template), .name = "fz", .parts = fuzz_parts, .part_count = 3,
};

static struct kui_props props(struct reader *r)
{
    struct kui_props p = { .size = sizeof p };
    uint8_t has = byte(r);
    p.flags = byte(r);
    if (p.flags & 0x80)                             /* 1.1-1.5's flags (bits 7-14), and
                                                       bit 15, which no version knows */
        p.flags = (p.flags & 0x7F) | (uint32_t)byte(r) << 7 | (uint32_t)(byte(r) & 1) << 15;
    if (has & 1)
        p.key = kui_key_n("k", byte(r) & 7);        /* small: duplicates happen */
    if (has & 2) {
        p.width.mode = byte(r) % 4;                 /* 3: out of range */
        p.width.value = (uint16_t)(byte(r) * 3);
        p.height.mode = byte(r) % 4;
        p.height.value = (uint16_t)(byte(r) * 3);
    }
    if (has & 4) {
        p.min_width = byte(r);
        p.max_width = byte(r);
        p.min_height = byte(r);
        p.max_height = byte(r);
    }
    if (has & 8) {
        uint8_t pad = byte(r);
        p.pad = KUI_EDGES(pad % 40);
        p.gap = byte(r) % 40;
        p.align_x = byte(r) % 4;
        p.align_y = byte(r) % 4;
        p.columns = byte(r);
    }
    if (has & 16) {
        p.variant = byte(r) % 7;            /* a button's tool, and past it */
        p.font = byte(r) % 9;
        p.text_align = byte(r) % 4;
        p.radius = byte(r);
    }
    if (has & 32) {
        p.background = (struct kui_color){ (uint8_t)(byte(r) % 4), byte(r) * 0x01010101u };
        p.border = (struct kui_color){ (uint8_t)(byte(r) % 3), byte(r) };
        p.color = (struct kui_color){ (uint8_t)(byte(r) % 3), byte(r) };
    }
    if (has & 64)
        p.msg = byte(r);
    if (has & 128) {
        p.name = "named";
        uint8_t extra = byte(r);        /* TK3c: tooltips and shortcuts, bad ones too */
        if (extra & 1)
            p.tooltip = (extra & 2) ? "A tip" : "";
        if (extra & 4)
            p.shortcut = (uint32_t)(byte(r) % 9) << 16 | byte(r) % 40;
        if (extra & 8)
            p.font_size = (uint16_t)(byte(r) * 2);  /* past the limit too */
    }
    return p;
}

static void check_paint(kui_ui *ui, struct gfx_surface *inc)
{
    static uint32_t full_pixels[W * H];
    struct gfx_surface full;
    memset(full_pixels, 0, sizeof full_pixels);
    gfx_surface_init(&full, full_pixels, W, H, W);
    kui_paint(ui, inc, false);
    kui_paint(ui, &full, true);
    if (memcmp(full_pixels, inc->pixels, sizeof full_pixels) != 0)
        abort();
}

static void check_meaning(const kui_ui *ui)
{
    static char text[1 << 17];
    size_t need = kui_meaning(ui, NULL, 0);
    size_t got = kui_meaning(ui, text, sizeof text);
    if (need != got || (got < sizeof text && strlen(text) != got))
        abort();
}

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc;
    (void)argv;
    if (!kui_host_fonts("res/fonts/fonts.kfp") ||
        !gfx_surface_init(&picture, picture_pixels, 5, 3, 5))
        abort();
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    struct reader r = { data, size, 0 };
    uint64_t now = 100000;              /* ms: each input's own clock */
    /* the clipboard starts the same for every input, so each replays alike */
    memcpy(clip_text, clip_start, sizeof clip_start - 1);
    clip_size = sizeof clip_start - 1;
    bar_count = 0;
    struct kui_config config = { .size = sizeof config, .max_elements = 512,
                                 .text_bytes = 4096 };
    kui_ui *ui = NULL;
    if (kui_create(&config, &ui) != 0)
        abort();
    uint32_t template_id = 0;
    static const struct kui_clipboard clipboard = { sizeof clipboard, clip_get, clip_put, NULL };
    kui_set_clipboard(ui, &clipboard);
    if (kui_class_add(ui, "fz", fuzz_setters, 3) != 0 ||
        kui_template_add(ui, &fuzz_template, &template_id) != 0 || template_id != 1)
        abort();
    static uint32_t inc_pixels[W * H];
    struct gfx_surface inc;
    memset(inc_pixels, 0, sizeof inc_pixels);
    gfx_surface_init(&inc, inc_pixels, W, H, W);

    bool building = false;
    for (int steps = 0; r.at < r.size && steps < 2000; steps++) {
        uint8_t op = byte(&r);
        if (!building && op % 10 < 5) {
            kui_begin(ui, W, H);
            building = true;
        }
        switch (op % 10) {
        case 0: {
            static const enum kui_kind kinds[] = { KUI_ROW, KUI_COLUMN, KUI_STACK, KUI_GRID,
                                                   KUI_SCROLL, KUI_TEXT, KUI_ITEM, KUI_CELL,
                                                   KUI_LIST, KUI_LAYER };
            struct kui_props p = props(&r);
            uint8_t pick = byte(&r) % 15;
            if (pick == 14) {           /* a share bar: shares of any size, to 2^64 */
                kui_open(ui, KUI_SHAREBAR, &p);
                uint32_t shares = byte(&r) % 7;
                for (uint32_t k = 0; k < shares; k++) {
                    uint8_t how = byte(&r);
                    struct kui_props sh = props(&r);
                    sh.key = kui_key_n("share", k);
                    sh.variant = how % 3;           /* 2: out of range */
                    sh.share = (how & 8) ? UINT64_MAX >> (byte(&r) % 64)
                                         : (uint64_t)byte(&r) << (byte(&r) % 56);
                    sh.value = (int32_t)(int16_t)(byte(&r) << 8 | byte(&r));
                    sh.max = (int32_t)(int16_t)(byte(&r) << 8 | byte(&r));
                    kui_open(ui, KUI_SHARE, &sh);
                    if (how & 16)
                        kui_text_n(ui, NULL, "PHOTOS", 6);
                    if (!(how & 32))        /* else left open: closed later (or not) */
                        kui_close(ui);
                }
                break;                      /* the bar: closed by a later op (or not) */
            }
            if (pick == 13) {           /* a calendar's grid, with anything in it */
                kui_open(ui, KUI_CALENDAR, &p);
                break;
            }
            if (pick == 10) {           /* a group box: two levels open */
                kui_group_open(ui, &p, (byte(&r) & 1) ? "Group" : "a much longer group title");
                break;
            }
            if (pick == 11) {           /* an expander: one or two levels */
                kui_expander_open(ui, &p, "Expander", (byte(&r) & 1) != 0);
                break;
            }
            if (pick == 12) {           /* a card */
                p.background = KUI_TOKEN(KUI_C_CARD);
                p.radius = 8;
                kui_open(ui, KUI_COLUMN, &p);
                break;
            }
            enum kui_kind kind = kinds[pick];
            if (kind == KUI_LAYER) {
                /* a pop-up: any style and placement (one of each out of
                 * range), anchored to an element that may or may not be
                 * there, anywhere in or out of the window; opened inside
                 * anything (its parent is the window all the same) */
                uint8_t how = byte(&r);
                p.variant = how % 7;            /* 6: out of range */
                p.placement = (how >> 3) % 7;
                p.anchor = (how & 0x80) ? byte(&r)
                         : kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                        kui_key_n("k", byte(&r) & 7));
                p.at_x = (int32_t)(int16_t)(byte(&r) << 8 | byte(&r)) * 65535;   /* to near ±2^31 */
                p.at_y = (int32_t)(int16_t)(byte(&r) << 8 | byte(&r)) * 65535;   /* to near ±2^31 */
                if (p.variant == KUI_LAYER_DIALOG && (how & 4))
                    kui_dialog_open(ui, &p, "Title");
                else
                    kui_layer_open(ui, &p);
                break;                      /* closed by a later op (or not) */
            }
            if (kind == KUI_LIST) {
                /* a list: any count (to billions), any item size; then some
                 * of the items it asks for, and some it doesn't */
                uint8_t c = byte(&r);
                p.count = c < 200 ? c : (uint32_t)c << (byte(&r) % 24);
                p.item_height = byte(&r) % 40;
                p.item_width = byte(&r) % 140;
                p.variant = byte(&r) % 4;
                p.level = byte(&r);
                struct kui_range in = kui_list_open(ui, &p);
                if (in.count > 0 && (in.first > p.count || in.count > p.count - in.first))
                    abort();                /* a range past the list */
                uint32_t want = in.count < 8 ? in.count : 8;
                for (uint32_t k = 0; k < want; k++) {
                    struct kui_props item = { .size = sizeof item,
                                              .key = kui_key_n("item", in.first + k),
                                              .value = (int32_t)(in.first + k),
                                              .checked = (byte(&r) & 1) != 0,
                                              .level = byte(&r) % 4 };
                    kui_open(ui, KUI_ITEM, &item);
                    kui_text_n(ui, NULL, "row", 3);
                    kui_close(ui);
                }
                break;                      /* closed by a later op (or not) */
            }
            kui_open(ui, kind, &p);
            break;
        }
        case 1:
            kui_close(ui);
            break;
        case 2:
        case 3: {
            struct kui_props p = props(&r);
            size_t length = byte(&r) % 64;
            if (length > r.size - r.at)
                length = r.size - r.at;
            if (op % 10 == 2)
                kui_text_n(ui, &p, (const char *)r.data + r.at, length);
            else
                kui_button_n(ui, &p, (const char *)r.data + r.at, length);
            r.at += length;
            break;
        }
        case 4: {
            struct kui_props p = props(&r);
            uint8_t what = byte(&r);
            p.painter = (what & 0x40) ? &state_painter : &painter;
            p.checked = what & 0x10;
            p.mark = byte(&r) % (KUI_MARK_COUNT + 1);              /* one out of range */
            if (what & 0x20)
                p.classes = (what & 0x40) ? "fz nope" : "fz";
            if (what & 0x80)
                p.template_id = byte(&r) % 3;   /* 2: unknown */
            if (what & 0x08) {
                p.setters = fuzz_setters;
                p.setter_count = byte(&r) % 5;  /* the last one is bad */
            }
            /* the value fields, wild: ranges backwards, empty, huge */
            p.value = (int32_t)(int8_t)byte(&r) * 1000;
            p.min = (int32_t)(int8_t)byte(&r);
            p.max = (int32_t)(int8_t)byte(&r) * ((what & 1) ? 1 : 100000);
            p.step = (int32_t)(int8_t)byte(&r);
            p.warn_at = byte(&r) % 64;
            p.danger_at = byte(&r) % 128;
            if (what & 0x04)
                p.image = &picture;
            if (what & 0x02) {
                p.placeholder = "Type here";
                p.max_length = byte(&r) % 64;     /* 0: the default */
            }
            switch (byte(&r) % 37) {
            case 0: kui_custom_p(ui, &p); break;
            case 35:                    /* 1.4: a custom element with a scroll bar */
                if (bar_count < FUZZ_BARS) {
                    struct kui_scrollbar *sb = &bars[bar_count];
                    read_bar(&r, sb);
                    bar_painters[bar_count] = (struct kui_painter){
                        .paint = paint_bar, .user = sb, .version = bar_version(sb) };
                    p.painter = &bar_painters[bar_count++];
                }
                kui_custom_p(ui, &p);
                break;
            case 36:                    /* 1.4: a bar alone, anywhere */
                check_bar(&r);
                break;
            case 1: kui_box_p(ui, &p); break;
            case 2: kui_mark_p(ui, &p); break;
            case 3: kui_control_n(ui, KUI_CHECKBOX, &p, "Check", 5); break;
            case 4: kui_control_n(ui, KUI_SWITCH, &p, "Switch", 6); break;
            case 5: kui_control_n(ui, KUI_RADIO, &p, "Radio", 5); break;
            case 6: kui_control_n(ui, KUI_LINK, &p, "Link", 4); break;
            case 7: kui_control_n(ui, KUI_BADGE, &p, "12", 2); break;
            case 8: kui_control_n(ui, KUI_PROGRESS, &p, NULL, 0); break;
            case 9: kui_control_n(ui, KUI_SLIDER, &p, NULL, 0); break;
            case 10: kui_control_n(ui, KUI_SEGMENT, &p, "Seg", 3); break;
            case 11: kui_control_n(ui, KUI_SPINNER, &p, NULL, 0); break;
            case 12: kui_image_p(ui, &p); break;
            case 13: kui_control_n(ui, KUI_FIELD, &p, "Hello", 5); break;
            case 14: kui_control_n(ui, KUI_PASSWORD, &p, "secret", 6); break;
            case 15: kui_control_n(ui, KUI_TEXTAREA, &p, "one\ntwo\n\nfour", 13); break;
            case 16: kui_control_n(ui, KUI_SPINBOX, &p, NULL, 0); break;
            case 17: kui_control_n(ui, (what & 1) ? KUI_HEADER : KUI_DISCLOSURE, &p, "Name", 4);
                     break;
            case 18:
                p.detail = (what & 1) ? "Ctrl+Q" : NULL;
                p.variant = what % 4;           /* 3: out of range */
                kui_control_n(ui, KUI_MENU_ITEM, &p, "Item", 4);
                break;
            case 19:                    /* access keys: marked, doubled, dangling */
                kui_control_n(ui, (what & 1) ? KUI_MENU_ITEM : KUI_MENU_TITLE, &p,
                              (what & 2) ? "&File" : (what & 4) ? "A&&B&" : "File", 5);
                break;
            case 33: kui_command_p(ui, &p); break;
            case 34:                    /* a share out of its bar */
                p.share = (uint64_t)byte(&r) << 40;
                kui_open(ui, KUI_SHARE, &p);
                kui_close(ui);
                break;
            case 20: kui_control_n(ui, KUI_DROPDOWN, &p, "Medium", 6); break;
            case 21:
                p.variant = what % 3;           /* 2: out of range */
                kui_control_n(ui, KUI_TAB, &p, "Tab", 3);
                break;
            case 22: kui_control_n(ui, KUI_NAV, &p, "Home", 4); break;
            case 23:
                p.variant = what % 3;           /* 2: out of range */
                p.value = (int32_t)(int16_t)(byte(&r) << 8 | byte(&r));
                p.min = (int32_t)(int8_t)byte(&r) * 4;
                p.max = (int32_t)byte(&r) * 4;
                p.step = byte(&r) % 30;
                kui_control_n(ui, KUI_SPLITTER, &p, NULL, 0);
                break;
            case 24:
                p.variant = what % 3;
                kui_control_n(ui, KUI_CRUMB, &p, "Crumb", 5);
                break;
            case 25: {                          /* a path: up to past the limit */
                static const char *const crumbs[] = { "a", "bb", NULL, "dddd" };
                static const char *many[70];
                uint32_t count = what % 72;     /* 71: no list at all */
                for (uint32_t c = 0; c < count && c < 70; c++)
                    many[c] = crumbs[c % 4];
                kui_breadcrumb(ui, p.key, count == 71 ? NULL : many, count == 71 ? 3 : count,
                               p.msg, what & 64);
                break;
            }
            case 26:
                kui_empty_p(ui, &p, "Empty", (what & 1) ? "A hint" : NULL);
                break;
            case 28: {                          /* a month: any, bad ones too */
                struct kui_month m = {
                    .size = (what & 1) ? sizeof m : 4,
                    .year = (int32_t)(int16_t)(byte(&r) << 8 | byte(&r)),
                    .month = (int8_t)byte(&r) % 15,
                    .chosen = (int32_t)((uint32_t)byte(&r) << 24 | (uint32_t)byte(&r) << 16 |
                                        (uint32_t)byte(&r) << 8 | byte(&r)),
                    .today = 20261216, .marked = byte(&r) * 0x01010101u,
                };
                if (what & 2) {                 /* mostly real months */
                    m.year = 1 + m.year % 9999;
                    if (m.year < 1)
                        m.year += 9999;
                    m.month = 1 + (int32_t)(what >> 4) % 12;
                    if (what & 4)
                        m.chosen = m.year * 10000 + m.month * 100 + 1 + (what >> 3) % 31;
                }
                kui_calendar(ui, p.key, &m, p.msg, what & 8);
                break;
            }
            case 29:
                kui_date_picker_p(ui, &p, (what & 1) ? "2026-12-16" : "garbage", what & 2);
                break;
            case 30: {
                static const uint32_t colours[66] = { 0xFF2D7DD2u, 0x80FF0000u, 0 };
                uint32_t count = what % 67;     /* 65, 66: past the limit */
                kui_colours(ui, p.key, count == 66 ? NULL : colours, count == 66 ? 2 : count,
                            (int32_t)(int8_t)byte(&r), p.msg, what & 128);
                break;
            }
            case 31:
                p.variant = what % 32;          /* any bits, past the limit too */
                p.value = (int32_t)((uint32_t)byte(&r) << 24 | (uint32_t)byte(&r) << 16 |
                                    (uint32_t)byte(&r) << 8 | byte(&r));
                kui_control_n(ui, (what & 64) ? KUI_SWATCH : KUI_DAY, &p, "16", 2);
                break;
            case 32:
                p.variant = KUI_SPIN_TIME;
                p.value = (int32_t)(int16_t)(byte(&r) << 8 | byte(&r));
                p.step = byte(&r) % 61;
                kui_control_n(ui, KUI_SPINBOX, &p, NULL, 0);
                break;
            case 27:
                p.placement = what % 8;
                kui_toast_p(ui, &p, "Toast", (what & 2) ? "Body text that wraps" : NULL,
                            (what & 4) ? "14:30" : NULL);
                break;
            default:
                kui_infobar(ui, p.key, (enum kui_color_token)(what % 80), "Note", p.msg);
                break;
            }
            break;
        }
        case 5: {                       /* end the frame */
            if (!building)
                kui_begin(ui, W, H);
            building = false;
            int e = kui_end(ui);
            if (e != 0 && e != -E2BIG && e != -ENOSPC && e != -EEXIST && e != -EINVAL &&
                e != -ENOENT)
                abort();
            check_paint(ui, &inc);
            check_meaning(ui);
            break;
        }
        case 6:
        case 7: {                       /* an event */
            /* the typed bytes are the next ones of the input; the pointer is
             * taken before the fields below are read (an initializer's order
             * is not fixed in C) */
            size_t typed = byte(&r) % 8;
            if (typed > r.size - r.at)
                typed = r.size - r.at;
            const char *typed_at = (const char *)r.data + r.at;
            r.at += typed;
            struct kui_event ev = {
                .size = sizeof ev, .kind = byte(&r) % 10,
                .text = typed_at, .text_len = (uint32_t)typed,
                .x = byte(&r) % (W + 8) - 4, .y = byte(&r) % (H + 8) - 4,
                .delta = (int8_t)byte(&r), .button = byte(&r) % 4,   /* 3: a menu */
                .key = byte(&r) % 30, .modifiers = byte(&r) % 8,
            };
            if (ev.key == 29)
                ev.key = 'a' + byte(&r) % 26;     /* Ctrl+letters too */
            /* time goes on a little (or not at all, or backwards): double
             * clicks, and the caret's blink restarting */
            uint8_t step = byte(&r);
            now = step == 255 ? now - 1000 : now + step * 4u;
            ev.time_ms = (step & 1) ? now : 0;
            kui_event(ui, &ev);
            if (!building)
                check_paint(ui, &inc);
            break;
        }
        case 8: {                       /* an action on the focused element */
            kui_id id = kui_focused(ui);
            if (id == 0)
                id = byte(&r);
            kui_act(ui, id, byte(&r) % 5, byte(&r) % 4, 1);    /* 4: unknown */
            kui_act_value(ui, id, (int64_t)(int16_t)(byte(&r) << 8 | byte(&r)) * 99991,
                          byte(&r) % 4, 1);
            size_t typed = byte(&r) % 16;
            if (typed > r.size - r.at)
                typed = r.size - r.at;
            const char *typed_at = (const char *)r.data + r.at;
            r.at += typed;
            uint8_t source = byte(&r);          /* read after: argument order */
            kui_act_text(ui, id, typed_at, typed, source % 4, 1);
            uint8_t what = byte(&r), at = byte(&r), last = byte(&r);
            kui_act_choose(ui, id, what % 12, (int64_t)at - 2, (int64_t)last - 2, source % 4, 1);
            struct kui_msg m;
            while (kui_message(ui, &m)) {
                /* 1.4: each message to a copy of a bar (the drawn ones
                 * stay as described: their pixels are the diff's) */
                if (bar_count > 0) {
                    struct kui_scrollbar sb = bars[m.msg % bar_count];
                    uint32_t did = kui_scrollbar_pointer(&sb, &m, m.x, m.y, 100);
                    int64_t total = sb.total > 0 ? sb.total : 0;
                    int64_t visible = sb.visible < 0 ? 0 : sb.visible > total ? total : sb.visible;
                    if ((did & KUI_SCROLLBAR_MOVED) &&
                        (sb.position < 0 || sb.position > total - visible))
                        abort();
                }
            }
            if (!building)
                check_paint(ui, &inc);
            break;
        }
        default:
            if (byte(&r) & 1) {         /* time passes: the caret, spinners */
                now += (uint64_t)byte(&r) * 41u;
                uint32_t wait = kui_tick(ui, now);
                if (wait != UINT32_MAX && wait > 530)
                    abort();            /* it never sleeps past a blink */
                if (!building)
                    check_paint(ui, &inc);
                break;
            }
            uint8_t how = byte(&r);
            kui_set_scale(ui, 100 + how % 3 * 50);
            if (how & 4) {              /* 1.5: the person's high contrast, on or off:
                                           forced colours, the ring always shown */
                struct kui_choices c = *kui_get_choices(ui);
                c.high_contrast = (how & 8) != 0;
                if (how & 16)
                    c.size = (uint32_t)offsetof(struct kui_choices, high_contrast);
                if (kui_set_choices(ui, &c) != 0)
                    abort();            /* valid choices, either size */
                kui_set_theme(ui, c.high_contrast ? kui_theme_builtin_high_contrast() : NULL);
                if (kui_high_contrast(ui) != kui_get_choices(ui)->high_contrast &&
                    kui_get_choices(ui)->high_contrast)
                    abort();            /* on: the window is drawn in it */
            }
            break;
        }
    }
    if (building) {
        kui_end(ui);
        check_paint(ui, &inc);
        check_meaning(ui);
    }
    kui_destroy(ui);
    return 0;
}
