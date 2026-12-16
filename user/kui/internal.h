/*
 * internal.h - what the parts of Kovalen UI's core share (not for
 * programs; they include kui/kui.h).
 *
 *   core.c    the frame: building the tree, ids, records, the diff,
 *             input, focus, messages, actions
 *   layout.c  sizes and places every element (six passes, below)
 *   paint.c   draws elements from the theme's tokens
 *   meaning.c the meaning tree as text
 *
 * THE TREE of one frame is an array of nodes in the order they were
 * described (pre-order: a parent before its children, siblings in order),
 * linked by index. Children always come after their parent, so a pass
 * over the array backwards sees children before parents (sizes from the
 * content up) and forwards sees parents first (space handed down).
 *
 * RECORDS keep, per id, what must outlive a frame: where the element was
 * and how it looked (for the diff), and its scroll position. They live
 * in an open-addressing hash table rebuilt every frame from the nodes;
 * the last frame's table is kept beside it until the diff is done.
 */
#ifndef KUI_INTERNAL_H
#define KUI_INTERNAL_H

#include "kui/sys.h"
#include "kui/kui.h"

#define KUI_NONE        (-1)
#define KUI_PX_LIMIT    (1 << 20)       /* no size or offset beyond this      */

struct kui_node {
    uint8_t  kind;                      /* enum kui_kind                      */
    uint8_t  depth;                     /* the root is 0                      */
    int32_t  parent, first, last, next; /* indices, KUI_NONE                  */
    uint32_t children;
    kui_id   id;
    struct kui_props p;                 /* as given; p.name and p.painter are
                                           not used from here (copied below)  */
    struct kui_painter painter;
    uint32_t text, text_len;            /* offsets into the frame's text      */
    uint32_t name, name_len;
    uint32_t record;                    /* index in the current record table  */
    /* layout */
    int32_t  nat_w, nat_h;              /* what the content asks for          */
    int32_t  content_h;                 /* KUI_SCROLL: its children's height  */
    struct gfx_rect r;                  /* where it is                        */
    struct gfx_rect clip;               /* what its ancestors let it show     */
    struct gfx_rect vis;                /* r within clip                      */
};

struct kui_record {
    kui_id   id;                        /* 0: empty slot                      */
    int32_t  node;                      /* in the frame that owns the table   */
    int32_t  scroll_y, scroll_max;      /* pixels                             */
    struct gfx_rect shown;              /* vis when last drawn                */
    uint64_t look;                      /* paint hash when last drawn         */
    bool     fresh;                     /* new this frame: nothing to compare */
    bool     matched;                   /* old table: found by the new frame  */
};

struct kui_table {
    struct kui_record *slots;
    uint32_t capacity;                  /* a power of two, or 0               */
    uint32_t count;
};

struct kui_ui {
    struct kui_theme theme;
    uint32_t scale;                     /* percent                            */
    uint32_t max_elements, text_bytes;

    /* the frame being described, then the last one ended */
    struct kui_node *nodes;
    uint32_t node_count, node_capacity;
    char    *text;
    uint32_t text_used;
    int32_t  open[KUI_MAX_DEPTH + 1];   /* the open containers, root at 0     */
    uint32_t open_depth;
    uint32_t skipped_depth;             /* inside containers left out         */
    int32_t  width, height;
    bool     building;                  /* between kui_begin and kui_end      */
    bool     ended;                     /* a frame has been ended and laid out */
    int      error;                     /* the first problem of this frame    */

    struct kui_table records, old_records;

    /* drawing */
    struct gfx_damage damage;
    bool     everything;                /* theme, scale or size changed       */

    /* input */
    kui_id   hot, pressed, focus;
    bool     focus_visible;             /* the ring: keyboard use, not clicks */
    bool     window_active;

    /* messages: a ring */
    struct kui_msg messages[KUI_MAX_MESSAGES];
    uint32_t msg_head, msg_count;
    uint64_t msg_lost;
};

/* core.c */
int32_t kui__px(const struct kui_ui *ui, int32_t points);
const char *kui__text(const struct kui_ui *ui, const struct kui_node *n);
const char *kui__name(const struct kui_ui *ui, const struct kui_node *n, size_t *length);
struct kui_record *kui__record(struct kui_ui *ui, const struct kui_node *n);
bool kui__interactive(const struct kui_node *n);
bool kui__focusable(const struct kui_node *n);

/* layout.c: every pass, from the sizes to the clips */
void kui__layout(struct kui_ui *ui);
/* Only the places (after a scroll): pass 6. */
void kui__place(struct kui_ui *ui);

/* paint.c */
const struct gfx_font *kui__font(const struct kui_ui *ui, const struct kui_node *n);
uint32_t kui__color(const struct kui_ui *ui, struct kui_color c, uint32_t fallback);
/* The hash of everything that decides how node i looks. */
uint64_t kui__look(const struct kui_ui *ui, int32_t i);
/* The area node i draws into: its visible part, and for an element that
 * can have the focus ring, the ring's margin around it. */
struct gfx_rect kui__shown(const struct kui_ui *ui, int32_t i);
void kui__paint_area(struct kui_ui *ui, struct gfx_surface *s, struct gfx_rect area);

#endif
