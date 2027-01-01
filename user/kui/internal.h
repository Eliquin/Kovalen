/*
 * internal.h - what the parts of Kovalen UI's core share (not for
 * programs; they include kui/kui.h).
 *
 *   core.c    the frame: building the tree, ids, records, the diff,
 *             input, focus, messages, actions
 *   layout.c  sizes and places every element (six passes, below)
 *   paint.c   draws elements from the theme's tokens
 *   meaning.c the meaning tree as text
 *   style.c   states, style classes, templates, and what a node looks like
 *             in its state (kui__visual)
 *   templates.c the built-in controls' templates (docs/DEFAULT_LOOK.md)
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
#define KUI_MAX_LAYERS  16              /* pop-ups at once                     */
#define KUI__BAR_MAX    10              /* menu bar titles the panel can show
                                           (WM_MENUBAR_MAX)                   */
#define KUI_PX_LIMIT    (1 << 20)       /* no size or offset beyond this      */
#define KUI__SPINNERS   16              /* spinners the tick keeps a list of  */
/* struct kui_ui ink: the nodes' ink (F6) unknown (placed since the last
 * diff), not found yet (the diff knows what each shows), or ready */
#define KUI__INK_NONE   0
#define KUI__INK_SHOWN  1
#define KUI__INK_READY  2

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
    uint16_t changed, changed_count;    /* a custom's parts in ui->changed    */
    uint32_t name, name_len;
    uint32_t record;                    /* index in the current record table  */
    /* styles and templates (TK2) */
    int32_t  owner;                     /* a template part: its control       */
    const struct kui_part *part;        /* ... and the part it was made from  */
    int32_t  ring;                      /* a control: the node its focus ring
                                           goes round (itself if none named)  */
    int32_t  ring_forced;               /* 1.5: ... under high contrast, where
                                           the ring always shows: also where
                                           `ring` is KUI_NONE (a text box's
                                           face, a list, a terminal)         */
    uint32_t setters, setter_count;     /* its own setters, in ui->setters    */
    uint16_t classes[KUI_ELEMENT_CLASSES];
    uint8_t  class_count;
    uint32_t placeholder, placeholder_len;  /* a text control's or an empty share
                                               bar's, in the frame's text */
    uint32_t list_first;                /* KUI_LIST: the first item described  */
    int32_t  in_layer;                  /* the layer it is in, or KUI_NONE     */
    uint32_t subtree_end;               /* KUI_LAYER: one past its last node   */
    uint32_t detail, detail_len;        /* a menu item's shortcut, in the frame's text */
    uint32_t list_cols;                 /* KUI_LIST: items across (tiles)     */
    uint32_t tooltip, tooltip_len;      /* TK3c: in the frame's text          */
    uint8_t  access;                    /* a menu title's or item's access key
                                           ('a'-'z', '0'-'9'; 0: none)       */
    uint32_t access_at;                 /* ... its byte in the shown label    */
    /* layout */
    int32_t  nat_w, nat_h;              /* what the content asks for          */
    int32_t  content_h;                 /* KUI_SCROLL: its children's height  */
    struct gfx_rect r;                  /* where it is                        */
    struct gfx_rect clip;               /* what its ancestors let it show     */
    struct gfx_rect vis;                /* r within clip                      */
    struct gfx_rect ink;                /* audit 15 (F6): where it and all inside
                                           it may paint (core.c find_ink);
                                           good while the ui's ink is READY  */
    /* 1.5: what its children are drawn on (kui__ground), kept for one pass
     * (diff, paint) while ground_stamp is the ui's */
    uint32_t ground_in, ground_stamp;
};

/* A text control's editing state (edit.c), kept by id like a scroll
 * position, made when first needed and wiped when the element goes. */
struct kui_edit {
    char    *text;                      /* the toolkit's copy, NUL-ended      */
    uint32_t len, cap;                  /* bytes; cap includes the NUL        */
    uint32_t caret, anchor;             /* byte offsets; selection [lo, hi)   */
    int32_t  scroll_x, scroll_y;        /* pixels                             */
    int32_t  goal_x;                    /* Up/Down keep this x; -1: none      */
    uint32_t pending;                   /* edit messages not yet taken        */
    bool     dirty;                     /* a spin box: typed, not yet sent    */
    bool     secret;                    /* a password: wiped, never copied    */
    uint64_t lent;                      /* K1344: ui->spent_epoch + 1 while a
                                           taken message's text points into
                                           `text` (0: none)                  */
};

/* K1344: an edit buffer a taken message's text points into, set aside
 * when kui_act_text had to replace the text before the promise was over
 * (struct kui_ui spent_blocks); wiped and freed with `spent`. */
struct kui__spent_block {
    struct kui__spent_block *next;
    char    *bytes;
    uint32_t cap;
};

/* A text kept for a message (struct kui_ui msg_copy). */
struct kui__text_copy {
    struct kui__text_copy *next;        /* in `spent`                          */
    uint32_t len;
    char     bytes[];                   /* len bytes and a NUL                */
};

struct kui_record {
    kui_id   id;                        /* 0: empty slot                      */
    struct kui_edit *edit;              /* text controls: their editing state */
    int32_t  node;                      /* in the frame that owns the table   */
    int32_t  scroll_y, scroll_max;      /* pixels                             */
    int32_t  view_w, view_h;            /* a list's inside, last laid out     */
    struct gfx_rect shown;              /* vis when last drawn                */
    uint64_t look;                      /* paint hash when last drawn         */
    uint64_t version;                   /* a custom's painter version then    */
    int32_t  sized_w, sized_h;          /* a custom's size last told (1.1
                                           KUI_WHAT_SIZE); -1: never         */
    uint32_t anchor;                    /* a KUI_MULTI list: where Shift ranges
                                           start, + 1 (0: none)              */
    bool     fresh;                     /* new this frame: nothing to compare */
    bool     matched;                   /* old table: found by the new frame  */
};

/* What a node looks like in its state (style.c). Colours are 0xAARRGGBB
 * (0: none); radius in pixels. */
struct kui_visual {
    uint32_t background, border, color;
    int32_t  radius;
    uint8_t  font;                      /* KUI_F_... + 1; 0: the body font    */
    uint16_t font_size;                 /* points; 0: the token's (TK4)       */
    bool     visible;
    bool     forced_face;               /* a literal face gave way (forced)   */
};

struct kui_class {
    char     name[KUI_CLASS_NAME];
    struct kui_setter *setters;
    uint32_t count;
};

struct kui_table {
    struct kui_record *slots;
    uint32_t capacity;                  /* a power of two, or 0               */
    uint32_t count;
};

struct kui_ui {
    struct kui_theme theme;             /* what is drawn (kui_get_theme)      */
    /* 1.5: the grounds kept during one pass over the tree (kui__ground_pass):
     * 0 outside a pass, when nothing is kept */
    uint32_t ground_stamp, ground_next;
    struct kui_theme given;             /* 1.5: what the program last set;
                                           theme is it, with High contrast
                                           black's colours while the person
                                           has high contrast on (drawn_theme) */
    uint32_t scale;                     /* percent                            */
    uint32_t max_elements, text_bytes;

    /* the frame being described, then the last one ended */
    struct kui_node *nodes;
    uint32_t node_count, node_capacity;
    char    *text;
    uint32_t text_used;
    uint32_t secret_lo, secret_hi;      /* the frame text holding passwords
                                           ([lo, hi), hi 0: none), wiped at the
                                           next kui_begin and at destroy (K522) */
    int32_t  open[KUI_MAX_DEPTH + 1];   /* the open containers, root at 0     */
    uint32_t open_depth;
    uint32_t skipped_depth;             /* inside containers left out         */
    uint8_t  element_how[KUI_MAX_DEPTH + 1];    /* kui_element's opens: how
                                           each is closed (layoutfile.c)      */
    uint32_t element_depth;
    int32_t  width, height;
    bool     building;                  /* between kui_begin and kui_end      */
    bool     ended;                     /* a frame has been ended and laid out */
    int      error;                     /* the first problem of this frame    */

    struct kui_table records, old_records;

    /* the frame's own setters (elements' .setters, copied) */
    struct kui_setter *setters;
    uint32_t setter_used, setter_capacity;
    /* style classes and the program's templates (kept until destroyed) */
    struct kui_class classes[KUI_MAX_CLASSES];
    uint32_t class_count;
    struct kui_template *templates[KUI_MAX_TEMPLATES];
    uint32_t template_count;
    /* layout files installed here (K528): each file's serial (unique for
     * the program's life, so a freed file's address reused by a new one
     * can't be mistaken for it) and its first template's id - a file's
     * templates are added one after the other */
    struct { uint64_t serial; uint32_t first_template; } layouts[KUI_MAX_LAYOUTS];
    uint32_t layout_count;
    /* this frame's changed parts of custom elements (kui_props.changed) */
    struct gfx_rect changed[KUI_CHANGED_MAX];
    uint32_t changed_used;

    /* drawing */
    struct gfx_damage damage;
    bool     everything;                /* theme, scale or size changed       */
    bool     sized;                     /* this frame told a custom its size  */

    /* input */
    kui_id   hot, pressed, focus;
    kui_id   slid;                      /* the slider that last sent a value  */
    kui_id   over;                      /* the action part under the pointer  */
    bool     rebuild;                   /* a list scrolled since kui_event began */
    uint32_t key_mods;                  /* 1.1: the modifiers of the key being
                                           handled (a text's messages carry
                                           them: Ctrl+Enter); 0 otherwise    */
    int32_t  layers[KUI_MAX_LAYERS];    /* this frame's layers, in order       */
    uint32_t layer_count;
    kui_id   return_focus;              /* where the keyboard goes back to when
                                           the pop-up that took it goes       */
    kui_id   reveal;                    /* the password whose eye is held     */
    struct kui_clipboard clipboard;     /* the platform's; zeroed: none       */
    int64_t  slid_value;                /* ... and the value                  */
    int32_t  grab;                      /* a splitter: where it was taken, in
                                           pixels from its leading edge       */
    bool     focus_visible;             /* the ring: keyboard use, not clicks */
    bool     focus_always;              /* the person's choice (K481): it stays */
    struct kui_choices choices;         /* the person's (K481): kui_set_choices */
    bool     window_active;

    /* time (kui_tick; TK3): the caret's blink, spinners, double-clicks */
    bool     caret_off;                 /* the blink's dark half              */
    bool     blink_restart;             /* input: the caret shows from now    */
    uint64_t blink_from;                /* ms when the blink (re)started      */
    uint64_t now;                       /* ms of the last kui_tick or event   */
    uint32_t spin_phase;                /* thousandths of a turn added to arcs */
    kui_id   click_id;                  /* the last press, for a double-click */
    uint64_t click_time;
    int32_t  click_x, click_y;

    /* TK3c: tooltips, menus under a resting pointer, the Alt key */
    kui_id   tip_over;                  /* the element with a tooltip under the
                                           pointer                           */
    uint64_t tip_since;                 /* ms it came under the pointer       */
    kui_id   tip_shown;                 /* the element whose tip is shown     */
    kui_id   tip_blocked;               /* a press or key hid its tip: none
                                           again until the pointer leaves it */
    kui_id   menu_hover;                /* a menu item under the pointer      */
    uint64_t menu_hover_since;
    bool     menu_hover_done;           /* its submenu was opened (or others
                                           closed) already                   */
    bool     alt_held;                  /* access keys are underlined         */
    kui_id   menubar_from;              /* where the keys were before F10     */
    /* Kovalen Look (K570): the desktop's panel shows the window's menu
     * bar. Meanwhile the bar takes no room here and a title's menu opens
     * at hosted_x[its index], at the window's top. */
    uint32_t hosted_count;              /* 0: the window has its own bar      */
    int32_t  hosted_x[KUI__BAR_MAX];
    int32_t  hosted_y;
    uint32_t tick_did;                  /* kui_tick_did                       */
    uint32_t press_mods;                /* modifiers when the pointer went down */
    int32_t  press_x, press_y;          /* 1.1: where it went down (a drag's start) */
    uint8_t  press_button;              /* 1.3: the button a KUI_TRACK element's
                                           press holds (1 left, 2 middle, 3
                                           right); 0 none                     */
    kui_id   focus_soon;                /* 1.1: kui_focus_soon's element      */
    kui_id   reveal_list;               /* 1.1: kui_list_reveal's list...      */
    uint32_t reveal_index;              /* ... and item                       */
    bool     revealed;                  /* it scrolled at kui_end: describe the
                                           frame again (other items in sight) */
    /* the scroll bar of kui's own scroll containers (KUI_SCROLL, KUI_LIST;
     * 24 December 2026): the container whose bar the pointer is near or
     * drags, and that bar's state (hot part, dragging, grab), as 1.4's
     * kui_scrollbar keeps it for a custom element */
    kui_id   bar_node;
    struct kui_scrollbar bar;
    bool     list_short;                /* a list described other items than
                                           its new size shows (lists_short):
                                           describe the frame again          */
    kui_id   select_id;                 /* 1.1: kui_text_select for a control */
    uint32_t select_from, select_to;    /* not yet drawn: done at kui_end     */

    /* messages: a ring */
    struct kui_msg messages[KUI_MAX_MESSAGES];
    uint32_t msg_head, msg_count;
    uint64_t msg_lost;
    /* audit 15 (F10, docs/AI.md 3.1): a text message's own copy of its
     * text, for the rare case the box was written by another hand before
     * the program took it (core.c kui_message has the rule); NULL: the box's
     * text when taken. Taken copies wait in `spent` until the next event or
     * kui_end, as long as kui_msg.text is promised to stay. */
    struct kui__text_copy *msg_copy[KUI_MAX_MESSAGES];
    struct kui__text_copy *spent;
    /* K1344: the edit buffers taken messages still point into, set aside
     * by kui_act_text, and the count of free_spent calls (a taken text is
     * good while its edit's `lent` is this + 1) */
    struct kui__spent_block *spent_blocks;
    uint64_t spent_epoch;
    /* agents (TK8a): the window's switch, the last refusal's words, the
     * watcher of every agent's action */
    enum kui_agents agents;
    bool     as_root;                   /* K539: the program runs as root:
                                           no agent acts here, ever         */
    const char *refusal;
    kui_agent_watch_fn agent_watch;
    void    *agent_watch_user;
    bool     inspect;                   /* kui_inspect allowed (TK8c)         */
    uint8_t  ink;                       /* audit 15: KUI__INK_... - whether the
                                           nodes' ink is of their places now  */
    /* audit 15 (F5): the spinners kui_end found, for the tick (spinners
     * past KUI__SPINNERS: spin_many, and the tick looks at every node) */
    int32_t  spinners[KUI__SPINNERS];
    uint32_t spinner_count;
    bool     spin_many;
};

#ifdef KUI_HOST
/* Tests: what kui__on_screen believes about the program's account (the
 * build machine's tests may well run as root; they say instead). */
extern bool kui__test_as_root;
#endif
/* K539: the runner's window is on the screen: agents are refused in it
 * when the program runs as root (core.c agent_gate). */
void kui__on_screen(kui_ui *ui);
void kui__app_on_screen(kui_app *app);  /* the app's windows, now and later */

/* core.c */
int32_t kui__px(const struct kui_ui *ui, int32_t points);
const char *kui__text(const struct kui_ui *ui, const struct kui_node *n);
const char *kui__name(const struct kui_ui *ui, const struct kui_node *n, size_t *length);
struct kui_record *kui__record(struct kui_ui *ui, const struct kui_node *n);
bool kui__interactive(const struct kui_node *n);
bool kui__focusable(const struct kui_node *n);
/* Audit 15 (F10): a message's own text. kui__copy_text makes one (NULL:
 * no memory); kui__live_text_slot is the newest waiting text message of
 * `element` that gives the box's text when taken (or -1), and
 * kui__keep_text gives that message `copy`; kui__post_owned posts m with
 * `copy` as its text (false: the queue is full, the copy is the
 * caller's). */
struct kui__text_copy *kui__copy_text(const char *text, uint32_t length);
void kui__copy_free(struct kui__text_copy *copy);
int32_t kui__live_text_slot(const struct kui_ui *ui, kui_id element);
void kui__keep_text(struct kui_ui *ui, int32_t slot, struct kui__text_copy *copy);
bool kui__post_owned(struct kui_ui *ui, const struct kui_msg *m, struct kui__text_copy *copy);
/* K1344: before kui_act_text replaces e's text with `need` bytes, the
 * buffer a taken message's text points into is set aside until the
 * promise is over and e gets a new one that holds them (0), or -ENOMEM
 * (nothing changed). */
int kui__edit_lend_check(struct kui_ui *ui, struct kui_edit *e, uint32_t need);

/* Container n's scroll bar as a kui_scrollbar (pixels; its hot part and
 * drag from ui->bar when it is ui->bar_node's): false when n doesn't
 * scroll or everything is in sight (core.c). */
bool kui__container_bar(const struct kui_ui *ui, const struct kui_node *n,
                        struct kui_scrollbar *out);

/* Kinds that scroll (their record's scroll_y), and kinds laid out as a
 * row of their children. */
static inline bool kui__scrolls(uint8_t kind)
{
    return kind == KUI_SCROLL || kind == KUI_LIST;
}
static inline bool kui__as_row(uint8_t kind)
{
    return kind == KUI_ROW || kind == KUI_ITEM || kind == KUI_CELL || kind == KUI_SHAREBAR;
}
/* A list's item size in pixels (core.c and layout.c must agree). */
int32_t kui__item_h(const struct kui_ui *ui, const struct kui_node *list);
int32_t kui__item_step(const struct kui_ui *ui, const struct kui_node *list);
int32_t kui__item_w(const struct kui_ui *ui, const struct kui_node *list);
int32_t kui__tile_step(const struct kui_ui *ui, const struct kui_node *list);   /* 1.1 */

/* date.c: Monday 0 ... Sunday 6 of a valid date; a month's length. */
int32_t kui__weekday(int32_t date);
int32_t kui__days_in_month(int32_t year, int32_t month);

/* core.c: layers */
bool kui__layer_takes_input(const struct kui_node *layer);

/* style.c */
bool kui__is_control(uint8_t kind);      /* drawn by a template            */
bool kui__takes_input(uint8_t kind);     /* pointer and keyboard           */
bool kui__checkable(uint8_t kind);       /* .checked means something       */
/* The state bits (KUI_ST_...) a node is drawn in: a part takes its
 * control's. */
uint32_t kui__state(const struct kui_ui *ui, int32_t i);
void kui__visual(const struct kui_ui *ui, int32_t i, struct kui_visual *v);
/* 1.5: a pass over the tree in which nothing's state or look changes (the
 * diff, a paint): what each element is drawn on is worked out once in it,
 * not once per text inside it. end after the pass. */
void kui__ground_pass(struct kui_ui *ui);
void kui__ground_pass_end(struct kui_ui *ui);
/* The same without the forced colours: for its font and radius only. */
void kui__visual_shape(const struct kui_ui *ui, int32_t i, struct kui_visual *v);
/* 1.5 forced colours (style.c): is the theme a high-contrast one; what
 * node i is drawn on (opaque); `ink`, or the theme's text or on-accent
 * colour if it contrasts less than tenths / 10 : 1 with `ground`. */
bool kui__forced(const struct kui_ui *ui);
uint32_t kui__ground(const struct kui_ui *ui, int32_t i);
uint32_t kui__ink_on(const struct kui_ui *ui, uint32_t ink, uint32_t ground, uint32_t tenths);
/* Resolve `.classes` and copy `.setters` for node i (from props p as
 * given); fails the frame with -ENOENT / -E2BIG as kui_end documents. */
void kui__take_style(struct kui_ui *ui, int32_t i, const struct kui_props *p);
/* The template control node i shows (built-in or the program's). */
const struct kui_template *kui__template_of(const struct kui_ui *ui, int32_t i);
void kui__style_free(struct kui_ui *ui);
void kui__style_truncate(struct kui_ui *ui, uint32_t classes, uint32_t templates);
void kui__app_end_tasks(kui_app *app);
/* ... only asked to stop, not waited for (kui_run, audit 15 X14: it closes
 * the windows before it waits, so a task stuck in I/O leaves no frozen
 * window on the screen). */
void kui__app_cancel_tasks(kui_app *app);
/* K1341: the id of a task whose work hasn't returned yet (and its
 * message number in *msg), or 0 when every task's has. kui_run waits for
 * them at most KUI__TASK_END_MS after asking them to stop, then ends the
 * whole process: a worker may still be using the program's data, so kui
 * must neither free the app under it nor return to the program. */
int kui__app_task_stuck(const kui_app *app, uint32_t *msg);
#define KUI__TASK_END_MS 5000u

/* 1.1, asking the window (app.c; kui_run carries them out). Each change
 * to the title or a tray icon raises its serial, so the runner sends only
 * what changed since it last looked. */
struct kui__tray {
    uint32_t msg;                       /* 0: not set                         */
    uint32_t serial;
    char     icon[KUI_TRAY_ICON_MAX];
    char     tip[KUI_TRAY_TIP_MAX];
    uint32_t item_count;
    struct { uint32_t flags; char label[KUI_TRAY_LABEL_MAX]; } items[KUI_TRAY_ITEMS_MAX];
};
uint32_t kui__app_title_serial(const kui_app *app);
/* Kovalen Look (K570): a menu bar's titles, as the panel shows them -
 * the window's own (not in a pop-up), in order, at most KUI__BAR_MAX. */
struct kui__bar_title {
    const char *text;                   /* in the frame's text, not NUL-ended  */
    uint32_t    len;
    uint32_t    access_at;              /* its access key's byte, or UINT32_MAX */
    bool        enabled, open, focused;
};
uint32_t kui__menubar(const struct kui_ui *ui, struct kui__bar_title out[KUI__BAR_MAX]);
void     kui__menubar_host(struct kui_ui *ui, uint32_t count, const int32_t *x, int32_t y);
bool     kui__menubar_open(struct kui_ui *ui, int32_t index);
/* Node n is a menu bar the panel shows now (it takes no room). */
bool     kui__bar_hosted(const struct kui_ui *ui, const struct kui_node *n);
/* Title node t's index on the bar while hosted, or -1. */
int32_t  kui__bar_index(const struct kui_ui *ui, int32_t t);
/* Kovalen Look (K570, wm/protocol.h): window 0 is the main one. Host:
 * count 0 gives the window its bar back. Open: the person chose title
 * `index` in the panel (-1: close the window's menus). */
void     kui__app_menubar_host(kui_app *app, uint32_t window, uint32_t count, const int32_t *x,
                               int32_t y);
bool     kui__app_menu_open(kui_app *app, uint32_t window, int32_t index);
bool     kui__app_take_front(kui_app *app);
const struct kui__tray *kui__app_tray_of(const kui_app *app, uint32_t id);
/* The watched handles, in the order they were added: how many (<= max). */
size_t   kui__app_watches(const kui_app *app, int *handles, size_t max);
/* A watched handle is ready: the watch ends and update gets its message.
 * false if it isn't watched (or the app is done). */
bool     kui__app_ready(kui_app *app, int handle, uint32_t ready);
/* A tray icon was clicked (what KUI_WHAT_TRAY, value the button 1-3) or
 * its menu's item chosen (KUI_WHAT_TRAY_MENU, value the index). */
bool     kui__app_tray_event(kui_app *app, uint32_t id, uint32_t what, int64_t value);
/* K792: the person changed the lens with their keys (the desktop said so):
 * what kui_magnify last asked becomes that, without asking again - so
 * the app asking for the old values later is sent, not taken as "as asked
 * already". Values out of range are ignored. */
void     kui__app_magnify_now(kui_app *app, int32_t width, int32_t height, uint32_t zoom_pct);
/* The person summoned the program: true if update took summon_msg (then
 * the app decides), false if there is none (kui_run fronts the window). */
bool     kui__app_summon(kui_app *app);
/* 1.1: several windows (app.c), for kui_run. Slot i's window (0 ..
 * KUI_WINDOWS_MAX - 1): false if the slot holds no open window. */
struct kui__window_info {
    uint32_t    id;
    const char *title, *icon;           /* valid until the next update        */
    int32_t     width, height;          /* points                             */
    bool        resizable;
    uint32_t    title_serial;
};
bool     kui__app_window_info(const kui_app *app, uint32_t slot, struct kui__window_info *out);
bool     kui__app_window_take_front(kui_app *app, uint32_t window);
/* The main window minimized by the person: minimize_msg to update. */
bool     kui__app_minimized(kui_app *app);
bool kui__person_only(const struct kui_ui *ui, int32_t i);
int  kui__act_text(kui_ui *ui, kui_id id, const char *text, size_t length,
                   enum kui_source source, uint32_t agent);
int  kui__fail(struct kui_ui *ui, int error);

/* core.c, for the other parts */
int32_t kui__node_of(const struct kui_ui *ui, kui_id id);
/* The KUI_RAW_KEYS element that has the keyboard now, or KUI_NONE. */
int32_t kui__raw_keys_node(const struct kui_ui *ui);
bool kui__post(struct kui_ui *ui, const struct kui_msg *m);
void kui__changed(struct kui_ui *ui);

/* edit.c */
bool kui__is_text(uint8_t kind);
struct kui_edit *kui__edit_of(struct kui_ui *ui, int32_t i);
void kui__edit_free(struct kui_edit *e);
void kui__edit_sync(struct kui_ui *ui);
void kui__edit_scroll(struct kui_ui *ui);
/* A scroll bar's thumb along a track of `track` pixels: its start (from
 * the track's start) and length, at least min_length; 0, 0 when nothing
 * can be scrolled. Any numbers: clamped, and no product overflows
 * (scrollbar.c). */
void kui__scroll_thumb(int32_t track, int32_t min_length, int64_t visible, int64_t total,
                       int64_t position, int64_t range, int32_t *at, int32_t *length);
void kui__edit_taken(struct kui_ui *ui, kui_id element);
void kui__edit_leave(struct kui_ui *ui, kui_id id);
bool kui__edit_key(struct kui_ui *ui, int32_t c, const struct kui_event *ev);
bool kui__edit_text(struct kui_ui *ui, int32_t c, const char *bytes, size_t length);
void kui__edit_pointer(struct kui_ui *ui, int32_t c, int32_t x, int32_t y, bool extend);
void kui__spin_step(struct kui_ui *ui, int32_t c, int direction);
/* K566: kui_act_value on spin box c, as if `source` typed `value` and
 * pressed Enter: clamped to its range (a time picker's 00:00-23:59), not
 * moved onto a step - a person's typed value isn't either. 0; -ENOMEM no
 * edit state; -ENOSPC the queue is full. */
int kui__spin_set(struct kui_ui *ui, int32_t c, int64_t value, enum kui_source source,
                  uint32_t agent);
uint64_t kui__edit_look(const struct kui_ui *ui, int32_t part);
void kui__edit_word(struct kui_ui *ui, int32_t c);
void kui__edit_choose(struct kui_edit *e, uint32_t anchor, uint32_t caret);
void kui__edit_paint(const struct kui_ui *ui, struct gfx_surface *s, int32_t part,
                     const struct kui_visual *v);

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

/* shortcut.c: access keys (a menu label's "&File") and shortcuts. The
 * label of `length` bytes at `text` is rewritten in place without its
 * marks; returns its new length, and the key (0: none) and its byte. */
uint32_t kui__access(char *text, uint32_t length, uint8_t *key, uint32_t *at);
bool kui__shortcut_valid(uint32_t shortcut);
/* core.c: whether access keys are underlined now (Alt held, or the menus
 * used from the keyboard). */
bool kui__access_shown(const struct kui_ui *ui);

/* style.c: whether a setter is in range (kui_class_add's check), and the
 * first problem with a template, or NULL (kui_template_add's check). */
bool kui__setter_valid(const struct kui_setter *s);
const char *kui__template_check(const struct kui_template *t);

/* meaning.c: an element's role in the meaning tree. */
const char *kui__role(uint8_t kind, uint8_t variant);

/* catalog.c: the properties' numbers, in the catalogue's order (which is
 * the order a saved layout file writes them in). */
enum {
    KUI__P_KEY, KUI__P_TEXT, KUI__P_TITLE, KUI__P_HINT, KUI__P_VARIANT, KUI__P_DISABLED,
    KUI__P_CHECKED, KUI__P_OPEN, KUI__P_VALUE, KUI__P_MIN, KUI__P_MAX, KUI__P_STEP,
    KUI__P_WARN_AT, KUI__P_DANGER_AT, KUI__P_MSG, KUI__P_PLACEHOLDER, KUI__P_MAX_LENGTH,
    KUI__P_DETAIL, KUI__P_MARK, KUI__P_STATUS, KUI__P_NAME, KUI__P_CLASSES, KUI__P_TEMPLATE,
    KUI__P_WIDTH, KUI__P_HEIGHT, KUI__P_MIN_WIDTH, KUI__P_MAX_WIDTH, KUI__P_MIN_HEIGHT,
    KUI__P_MAX_HEIGHT, KUI__P_PAD, KUI__P_GAP, KUI__P_ALIGN_X, KUI__P_ALIGN_Y, KUI__P_COLUMNS,
    KUI__P_BACKGROUND, KUI__P_BORDER, KUI__P_COLOR, KUI__P_RADIUS, KUI__P_FONT,
    KUI__P_TEXT_ALIGN, KUI__P_WRAP, KUI__P_CLIP, KUI__P_FOCUSABLE, KUI__P_LEVEL,
    KUI__P_PLACEMENT, KUI__P_ANCHOR, KUI__P_AT_X, KUI__P_AT_Y, KUI__P_COUNT,
    KUI__P_ITEM_HEIGHT, KUI__P_ITEM_WIDTH,
    KUI__P_TOOLTIP, KUI__P_SHORTCUT, KUI__P_MULTI,     /* TK3c */
    KUI__P_FONT_SIZE, KUI__P_TRACK,                     /* TK4 */
    KUI__P_SHARE,                                       /* TK4c */
    KUI__P_PERSON_ONLY,                                 /* TK8a */
    /* a template's parts only */
    KUI__P_SOURCE, KUI__P_PART, KUI__P_BIND, KUI__P_FILL, KUI__P_SHOW,
    /* 1.1 (K532): after the part-only ones, so no property's number (a
     * bit of kui_cat_element.props) moves */
    KUI__P_CURSOR,
    /* 1.5 (TK9): past 1.0's 64-bit mask (kui_cat_element.props); kui's own
     * sets are two words (kui__props) */
    KUI__P_CONTENT_COLORS,
    /* 1.7 (K683): KUI_WHEEL_PASSES, on elements that take track */
    KUI__P_WHEEL_PASSES,
    KUI__P_TOTAL
};
/* A bit of the first 64 properties' mask (1.0's kui_cat_element.props). */
#define KUI__BIT(p) (1ull << (p))
/* Every one of the first 64 properties. */
#define KUI__ALL_PROPS (~0ull)
_Static_assert(KUI__P_CONTENT_COLORS == 64, "1.0's 64 properties come first");
_Static_assert(KUI__P_TOTAL <= 128, "kui property sets are two 64-bit words");

/* A set of properties: lo the first 64 (as kui_cat_element.props), hi the
 * later ones (property 64 + i is hi's bit i). */
struct kui__props {
    uint64_t lo, hi;
};
static inline bool kui__props_has(struct kui__props s, uint32_t p)
{
    return p < 64 ? ((s.lo >> p) & 1) != 0 : p < KUI__P_TOTAL && ((s.hi >> (p - 64)) & 1) != 0;
}
static inline void kui__props_add(struct kui__props *s, uint32_t p)
{
    if (p < 64)
        s->lo |= KUI__BIT(p);
    else if (p < KUI__P_TOTAL)
        s->hi |= KUI__BIT(p - 64);
}
struct kui_cat_element;
/* Every property element e takes (catalog.c; kui_catalog_has reads it). */
struct kui__props kui__element_props(const struct kui_cat_element *e);
/* The colour tokens infobar's status may name, in its words' order. */
extern const uint8_t kui__status_tokens[4];
/* Word number `index` of a space-separated list (NULL if there are fewer),
 * with its length; and the number of `word` in the list, or -1. */
const char *kui__word(const char *words, uint32_t index, size_t *length);
int32_t kui__word_index(const char *words, const char *word, size_t length);

#ifdef KUI_HOST
/* The host tests' look at the frame text just before kui_destroy frees it
 * (K522: no password may be left in it). NULL outside those tests. */
extern void (*kui__test_text_freed)(const char *text, uint32_t size);
/* ... and at Ctrl+V's buffer just before it is freed (audit 15, F9). */
extern void (*kui__test_paste_freed)(const char *buffer, size_t size);
/* ... and counts of the work a tick and a paint do (audit 15, F5 and F6):
 * the looks found (paint.c kui__look) and the nodes painting visited. */
extern uint64_t kui__test_looks, kui__test_visits;
#endif

#endif
