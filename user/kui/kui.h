/*
 * kui.h - Kovalen UI, the toolkit's core (docs/TOOLKIT.md; the look is
 * docs/DEFAULT_LOOK.md). TK1: the element tree, the diff by id, layout,
 * input and focus, drawing from the theme's tokens, and the meaning tree.
 * The declarative loop around it (kui_run, view/update) is TK3.
 *
 * HOW A FRAME WORKS. A program describes its whole window, every time
 * something changed, between kui_begin and kui_end:
 *
 *     kui_begin(ui, width, height);
 *     kui_column(ui, .pad = KUI_EDGES(16), .gap = 8) {
 *         kui_textf(ui, KUI_P(KUI_KEY("title")), "Clicks: %d", count);
 *         kui_row(ui, .gap = 8) {
 *             kui_button(ui, "Add one", KUI_KEY("add"), .msg = MSG_ADD);
 *             kui_button(ui, "Reset", KUI_KEY("reset"), .msg = MSG_RESET,
 *                        .flags = count == 0 ? KUI_DISABLED : 0);
 *         }
 *     }
 *     kui_end(ui);              // layout, then the diff: what changed
 *     kui_paint(ui, &surface);  // redraws only what changed
 *
 * The toolkit keeps nothing of the description but what it needs to
 * compare the next one with: each element's id, its rectangle and a hash
 * of how it looked. Elements are matched by id; an element whose look or
 * place changed, or that appeared or went away, is redrawn - nothing else.
 * State that belongs to an element and not to the program (the pointer
 * over it, a press, the keyboard focus, a scroll position) is kept by id
 * across frames, so it survives the rebuild.
 *
 * IDS. An element's id is its parent's id mixed with a key: KUI_KEY("add")
 * for a name, KUI_KEY_N("row", i) for the i-th of a list. Without a key an
 * element is known by its kind and place among its siblings, which is fine
 * for anything that never moves. Two siblings with the same id are an
 * error (kui_end returns -EEXIST) because their state would be confused.
 *
 * UNITS. Every size in the interface is in points; the toolkit multiplies
 * by the screen's scale (kui_set_scale) and rounds, so a program is right
 * on a high-resolution screen unchanged. Rectangles it gives back are in
 * pixels.
 *
 * LIMITS. A description is the program's input, and a program can have a
 * bug: the toolkit never crashes on one. Past the element limit, depth
 * limit or text space (struct kui_config), elements are left out, the
 * frame still draws, and kui_end returns the first error. A close without
 * an open is ignored and reported. Nothing here calls exit or aborts on
 * input; assertions guard only the toolkit's own logic.
 *
 * THREADS. One kui_ui is used by one thread. Nothing here blocks.
 *
 * STABILITY (TOOLKIT.md section 7). Handles are opaque; structs a program
 * fills begin with `size` (the KUI_P macros set it) so they can grow;
 * errors are negative errno values. Before API 1.0 (TK8) names may still
 * change; such changes are listed in PLAN.md.
 */
#ifndef KUI_KUI_H
#define KUI_KUI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "gfx/gfx.h"
#include "gfx/damage.h"
#include "kui/theme.h"

#define KUI_VERSION 1                   /* kui_version(): what this header is */
uint32_t kui_version(void);

typedef struct kui_ui kui_ui;
typedef uint64_t kui_id;

/* ---------------------------------------------------------- creating -- */

/* How big a frame may be. Zero fields take the defaults; larger than the
 * caps is refused (-EINVAL), so a typo can't ask for gigabytes. */
struct kui_config {
    uint32_t size;                      /* sizeof(struct kui_config)          */
    uint32_t max_elements;              /* default 16384, at most 262144      */
    uint32_t text_bytes;                /* per frame; default 256 KiB, <= 16 MiB */
};
#define KUI_DEFAULT_ELEMENTS   16384u
#define KUI_MAX_ELEMENTS       262144u
#define KUI_DEFAULT_TEXT       (256u * 1024u)
#define KUI_MAX_TEXT           (16u * 1024u * 1024u)
#define KUI_MAX_DEPTH          64       /* nesting                            */
#define KUI_MAX_MESSAGES       256      /* queued, not yet taken              */

/* A new toolkit state, with the built-in dark theme and scale 100. 0, or
 * -EINVAL (bad config), -ENOMEM. cfg may be NULL for the defaults. */
int  kui_create(const struct kui_config *cfg, kui_ui **out);
void kui_destroy(kui_ui *ui);

/* The theme to draw with (copied; everything is redrawn). */
void kui_set_theme(kui_ui *ui, const struct kui_theme *theme);
const struct kui_theme *kui_get_theme(const kui_ui *ui);
/* Pixels per 100 points: 100 to 400 (others are clamped). Relayout and
 * redraw everything at the next kui_end. */
void kui_set_scale(kui_ui *ui, uint32_t percent);
uint32_t kui_scale(const kui_ui *ui);
/* Points to pixels at the current scale. */
int32_t kui_px(const kui_ui *ui, int32_t points);

/* ------------------------------------------------- describing a frame -- */

enum kui_kind {
    KUI_ROW = 1,        /* children side by side, left to right               */
    KUI_COLUMN,         /* children one under another                         */
    KUI_STACK,          /* children on top of each other, later ones on top   */
    KUI_GRID,           /* children in .columns equal columns, row by row     */
    KUI_SCROLL,         /* a column in a viewport that scrolls up and down    */
    KUI_TEXT,           /* a line (or with KUI_WRAP, a paragraph) of text     */
    KUI_BUTTON,         /* a push button (look_button's look)                 */
    KUI_CUSTOM,         /* drawn by the program (struct kui_painter)          */
    KUI_KIND_COUNT
};

/* A colour: none (0), one of the theme's tokens, or a fixed colour. */
struct kui_color {
    uint8_t  kind;                      /* 0 none, 1 token, 2 0xAARRGGBB      */
    uint32_t value;
};
#define KUI_TOKEN(t)  ((struct kui_color){ .kind = 1, .value = (uint32_t)(t) })
#define KUI_ARGB(v)   ((struct kui_color){ .kind = 2, .value = (uint32_t)(v) })

/* A length on one side: what to be as wide (or tall) as. */
enum kui_size_mode {
    KUI_SIZE_FIT = 0,   /* as big as the content (the default)                */
    KUI_SIZE_FIXED,     /* exactly .value points                              */
    KUI_SIZE_GROW,      /* a share of the space left, weight .value (0 = 1)   */
};
struct kui_length {
    uint8_t  mode;
    uint16_t value;
};
#define KUI_FIT        ((struct kui_length){ .mode = KUI_SIZE_FIT, .value = 0 })
#define KUI_FIXED(pt)  ((struct kui_length){ .mode = KUI_SIZE_FIXED, .value = (uint16_t)(pt) })
#define KUI_GROW       ((struct kui_length){ .mode = KUI_SIZE_GROW, .value = 1 })
#define KUI_GROW_BY(w) ((struct kui_length){ .mode = KUI_SIZE_GROW, .value = (uint16_t)(w) })

/* Padding inside an element, in points. */
struct kui_edges {
    uint16_t left, top, right, bottom;
};
#define KUI_EDGES(n)       ((struct kui_edges){ .left = (n), .top = (n), .right = (n), .bottom = (n) })
#define KUI_EDGES_XY(x, y) ((struct kui_edges){ .left = (x), .top = (y), .right = (x), .bottom = (y) })

/* Where children sit when there is room left (.align_x, .align_y). */
enum kui_align { KUI_START = 0, KUI_CENTER, KUI_END };

enum kui_button_style {
    KUI_BUTTON_NORMAL = 0,
    KUI_BUTTON_PRIMARY,                 /* the accent: the window's main action */
    KUI_BUTTON_DANGER,                  /* red: deleting, erasing             */
    KUI_BUTTON_FLAT,                    /* no face until hovered (tool bars)  */
};

/* Flags (.flags). */
#define KUI_DISABLED   (1u << 0)        /* shown dimmed; no input; no actions */
#define KUI_WRAP       (1u << 1)        /* text: wrap to the width it is given */
#define KUI_CLIP       (1u << 2)        /* a container: cut children at its edge */
#define KUI_FOCUSABLE  (1u << 3)        /* a custom element takes the keyboard */
#define KUI_FLAG_MASK  0xFu

/* A custom element's drawing: called with a surface clipped to the
 * element, its rectangle in that surface, and the theme. `version` is the
 * program's count of changes to what it draws: when it changes, the
 * element is redrawn even if nothing else did. */
struct kui_painter {
    void   (*paint)(void *user, struct gfx_surface *s, struct gfx_rect r,
                    const struct kui_theme *theme, uint32_t scale);
    void    *user;
    uint64_t version;
};

/* Everything an element can be given. Zero is the default for every
 * field; the macros fill `size`. */
struct kui_props {
    uint32_t          size;             /* sizeof(struct kui_props)           */
    uint32_t          flags;            /* KUI_DISABLED ...                   */
    uint64_t          key;              /* KUI_KEY(...); 0: by position       */
    struct kui_length width, height;
    uint16_t          min_width, max_width;     /* points; max 0: no limit    */
    uint16_t          min_height, max_height;
    struct kui_edges  pad;
    uint16_t          gap;              /* points between children            */
    uint8_t           align_x, align_y; /* enum kui_align                     */
    uint8_t           columns;          /* KUI_GRID: 0 or 1 is one column     */
    uint8_t           style;            /* KUI_BUTTON: enum kui_button_style  */
    struct kui_color  background;       /* a container's or custom's face     */
    struct kui_color  border;           /* a 1-pixel edge                     */
    struct kui_color  color;            /* text colour (default: text token)  */
    uint16_t          radius;           /* corners, points                    */
    uint8_t           font;             /* KUI_FONT(KUI_F_...); 0: body       */
    uint8_t           text_align;       /* enum kui_align for text            */
    uint32_t          msg;              /* sent when activated; 0: none       */
    const char       *name;             /* meaning tree name, when the text
                                           isn't one (an icon button)          */
    const struct kui_painter *painter;  /* KUI_CUSTOM                         */
};
#define KUI_FONT(t) ((uint8_t)((t) + 1))

/* A key from a name, and from a name and a number (rows of a list). */
uint64_t kui_key(const char *name);
uint64_t kui_key_n(const char *name, uint64_t n);
#define KUI_KEY(name)      .key = kui_key(name)
#define KUI_KEY_N(name, n) .key = kui_key_n((name), (n))

/* Start a frame of width x height pixels (each 1 to 32768). */
void kui_begin(kui_ui *ui, int32_t width, int32_t height);
/* Open a container (ROW, COLUMN, STACK, GRID, SCROLL); close it after its
 * children. */
void kui_open(kui_ui *ui, enum kui_kind kind, const struct kui_props *p);
void kui_close(kui_ui *ui);
/* A leaf: text (UTF-8, `length` bytes, copied), a button with a label, a
 * custom element. */
void kui_text_n(kui_ui *ui, const struct kui_props *p, const char *text, size_t length);
void kui_button_n(kui_ui *ui, const struct kui_props *p, const char *label, size_t length);
void kui_custom_p(kui_ui *ui, const struct kui_props *p);
/* printf-style text (a C convenience over kui_text_n). */
void kui_textf(kui_ui *ui, const struct kui_props *p, const char *format, ...)
    __attribute__((format(printf, 3, 4)));
/* Lay out, compare with the last frame, and collect what to redraw.
 * 0, or the first problem in the description: -E2BIG (too many elements
 * or too deep), -ENOSPC (text space), -EEXIST (an id twice), -EINVAL (a
 * close without an open, a leaf where a container was expected, a frame
 * not begun, an open left unclosed). The frame is usable either way. */
int  kui_end(kui_ui *ui);

/* The C conveniences: a block per container, props as designated fields.
 *     kui_column(ui, .gap = 8, KUI_KEY("list")) { ...children... }
 * The block is a one-pass for loop: `break` inside it would skip the
 * close, so don't. */
#define KUI_P(...) (&(const struct kui_props){ .size = sizeof(struct kui_props), __VA_ARGS__ })
#define KUI__CAT2(a, b) a##b
#define KUI__CAT(a, b) KUI__CAT2(a, b)
#define KUI__BLOCK(ui, kind, ...)                                              \
    for (int KUI__CAT(kui_once_, __LINE__) = (kui_open((ui), (kind), KUI_P(__VA_ARGS__)), 0); \
         !KUI__CAT(kui_once_, __LINE__); KUI__CAT(kui_once_, __LINE__) = 1, kui_close(ui))
#define kui_row(ui, ...)    KUI__BLOCK(ui, KUI_ROW, __VA_ARGS__)
#define kui_column(ui, ...) KUI__BLOCK(ui, KUI_COLUMN, __VA_ARGS__)
#define kui_stack(ui, ...)  KUI__BLOCK(ui, KUI_STACK, __VA_ARGS__)
#define kui_grid(ui, ...)   KUI__BLOCK(ui, KUI_GRID, __VA_ARGS__)
#define kui_scroll(ui, ...) KUI__BLOCK(ui, KUI_SCROLL, __VA_ARGS__)
/* kui_text(ui, "Hello", .font = KUI_FONT(KUI_F_TITLE)) */
#define kui_text(ui, text, ...)    kui_text_z((ui), KUI_P(__VA_ARGS__), (text))
#define kui_button(ui, label, ...) kui_button_z((ui), KUI_P(__VA_ARGS__), (label))
#define kui_custom(ui, ...)        kui_custom_p((ui), KUI_P(__VA_ARGS__))
/* The same with NUL-terminated text (NULL is ""). */
void kui_text_z(kui_ui *ui, const struct kui_props *p, const char *text);
void kui_button_z(kui_ui *ui, const struct kui_props *p, const char *label);

/* ---------------------------------------------------- drawing a frame -- */

/* What changed since the last paint (pixel rectangles). */
const struct gfx_damage *kui_damage(const kui_ui *ui);
/* Draw what changed into s (the window's pixels, width x height as given
 * to kui_begin), or everything if `all`; then forget the damage. */
void kui_paint(kui_ui *ui, struct gfx_surface *s, bool all);

/* ------------------------------------------------------------ input -- */

enum kui_event_kind {
    KUI_EV_POINTER_MOVE = 1,            /* x, y                               */
    KUI_EV_POINTER_DOWN,                /* x, y, button (1 left)              */
    KUI_EV_POINTER_UP,                  /* x, y, button                       */
    KUI_EV_POINTER_LEAVE,               /* the pointer left the window        */
    KUI_EV_WHEEL,                       /* x, y, delta (lines; + is down)     */
    KUI_EV_KEY_DOWN,                    /* key, modifiers                     */
    KUI_EV_FOCUS_LOST,                  /* the window lost the keyboard       */
};
enum kui_key {
    KUI_KEY_TAB = 1, KUI_KEY_ENTER, KUI_KEY_SPACE, KUI_KEY_ESCAPE,
    KUI_KEY_UP, KUI_KEY_DOWN, KUI_KEY_PAGE_UP, KUI_KEY_PAGE_DOWN,
    KUI_KEY_HOME, KUI_KEY_END,
};
#define KUI_MOD_SHIFT (1u << 0)
#define KUI_MOD_CTRL  (1u << 1)
#define KUI_MOD_ALT   (1u << 2)

struct kui_event {
    uint32_t size;                      /* sizeof(struct kui_event)           */
    uint32_t kind;                      /* enum kui_event_kind                */
    int32_t  x, y;                      /* pixels, in the window              */
    int32_t  delta;                     /* KUI_EV_WHEEL                       */
    uint32_t button;
    uint32_t key;                       /* enum kui_key                       */
    uint32_t modifiers;
};

/* What kui_event did. */
#define KUI_HANDLED  (1u << 0)          /* the toolkit used the event         */
#define KUI_REDRAW   (1u << 1)          /* call kui_paint: damage was added   */
#define KUI_MESSAGE  (1u << 2)          /* messages are waiting (kui_message) */

/* Give the toolkit one input event (about the last frame ended). Returns
 * the KUI_HANDLED... bits; an unused event (a key no element took) is the
 * program's to handle. */
uint32_t kui_event(kui_ui *ui, const struct kui_event *e);

/* Who made a message happen (docs/AI.md: every action says whose it is). */
enum kui_source {
    KUI_SOURCE_PERSON = 0,              /* the pointer or the keyboard        */
    KUI_SOURCE_PROGRAM,                 /* the program itself (kui_act)       */
    KUI_SOURCE_AGENT,                   /* an AI agent acting for the person  */
};

/* A message from an element: the program's number (.msg) and where from. */
struct kui_msg {
    uint32_t size;                      /* sizeof(struct kui_msg)             */
    uint32_t msg;                       /* the element's .msg                 */
    kui_id   element;                   /* its id                             */
    uint32_t source;                    /* enum kui_source                    */
    uint32_t agent;                     /* KUI_SOURCE_AGENT: the agent's id   */
    int32_t  x, y;                      /* custom elements: pointer, in the
                                           element; else 0                    */
};
/* Take the oldest waiting message: true and *out filled, or false. */
bool kui_message(kui_ui *ui, struct kui_msg *out);
/* Messages refused because the queue was full (should stay 0). */
uint64_t kui_messages_lost(const kui_ui *ui);

/* --------------------------------------------- meaning (people and AI) -- */

/* What can be done to an element without a pointer: by the keyboard's
 * owner, an accessibility tool or an agent (C2). */
enum kui_action {
    KUI_ACT_PRESS = 1,                  /* a button or focusable custom       */
    KUI_ACT_FOCUS,                      /* give it the keyboard               */
};
/* Do `action` to the element `id` of the last frame, as `source` (and
 * `agent`). 0; -ENOENT no such element; -EPERM disabled; -ENOSYS the
 * element has no such action; -ENOSPC the message queue is full. */
int kui_act(kui_ui *ui, kui_id id, enum kui_action action, enum kui_source source,
            uint32_t agent);

/* The meaning tree of the last frame as versioned text (C1; "kui-meaning
 * 1"): one line per element - role, id, name, state, actions, rectangle -
 * indented by depth. Format in docs/TOOLKIT.md section 6. Writes at most
 * `size` bytes, NUL-terminated if size > 0; returns the length it needs
 * (without the NUL), like snprintf. */
size_t kui_meaning(const kui_ui *ui, char *buffer, size_t size);

/* ------------------------------------------------------ looking back -- */

/* The id an element with `key` under `parent` has (0 parent: the root). */
kui_id kui_child_id(kui_id parent, uint64_t key);
/* The rectangle (pixels) of element `id` in the last frame; false if none. */
bool kui_rect_of(const kui_ui *ui, kui_id id, struct gfx_rect *out);
/* The element with the keyboard, or 0. */
kui_id kui_focused(const kui_ui *ui);
/* Elements in the last frame. */
uint32_t kui_element_count(const kui_ui *ui);

#endif
