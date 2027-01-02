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

/* The API's version (docs/TOOLKIT.md section 7, rule 8). 1.0 was frozen
 * on 23 December 2026: from then on symbols are only ever added, and
 * tests/host/kui_api_1_0.c fails the build on anything else. Each 1.x
 * release that adds something raises KUI_VERSION_MINOR, so a program can
 * ask at run time whether the kui it runs with has what it needs. */
#define KUI_VERSION       1             /* kui_version(): the major version  */
#define KUI_VERSION_MINOR 15            /* kui_version_minor(): 1.x's x      */
uint32_t kui_version(void);
uint32_t kui_version_minor(void);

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

/* The theme to draw with (copied; everything is redrawn). 1.5: while the
 * person's choices (kui_set_choices) have high_contrast on, kui draws with
 * High contrast black's colours whatever theme is set (its sizes, fonts and
 * motion are kept); kui_get_theme gives what is drawn. */
void kui_set_theme(kui_ui *ui, const struct kui_theme *theme);
const struct kui_theme *kui_get_theme(const kui_ui *ui);
/* Pixels per 100 points: 100 to 400 (others are clamped). The last frame
 * is laid out again at once and redrawn whole at the next kui_paint. */
void kui_set_scale(kui_ui *ui, uint32_t percent);
uint32_t kui_scale(const kui_ui *ui);
/* The person's "always show the focus ring" (K481, Settings >
 * Accessibility): with it on, a click no longer hides the ring. */
void kui_set_focus_always(kui_ui *ui, bool on);

/*
 * The person's system-wide choices (K481) as the toolkit knows them -
 * Settings > Appearance, Accessibility and Regional. kui_run fills them
 * from the desktop (and keeps them current); a view reads them with
 * kui_get_choices to lay out a calendar's week or write a date. Plain
 * data, so every language binding can pass it.
 */
struct kui_choices {
    uint32_t size;                      /* sizeof(struct kui_choices)        */
    bool     dark;                      /* the dark theme (false: light)     */
    uint32_t accent;                    /* 0 blue ... KUI_ACCENT_COUNT - 1   */
    uint32_t scale;                     /* per cent, 100..200                */
    uint32_t text_size;                 /* per cent: 100, 125, 150           */
    bool     reduce_motion, focus_always;
    uint32_t week_start;                /* ISO weekday: 1 Monday ... 7 Sunday */
    uint32_t date_format;               /* KUI_DATE_DMY, _MDY or _YMD         */
    uint32_t temperature;               /* KUI_TEMP_CELSIUS or _FAHRENHEIT    */
    /* 1.5 (TK9): Settings > Accessibility > High contrast: every window in
     * "High contrast black", whatever .dark, .accent or the app's own
     * colours say (kui_app_follow). A program built before 1.5 passes the
     * 36-byte struct without it: that is taken as off. */
    bool     high_contrast;
};
enum { KUI_DATE_DMY, KUI_DATE_MDY, KUI_DATE_YMD };
enum { KUI_TEMP_CELSIUS, KUI_TEMP_FAHRENHEIT };
/* Store them (focus_always takes effect; the rest is for views to read
 * and for kui_app_follow). -EINVAL for a wrong size or a value out of
 * range: nothing changes then. .size is sizeof(struct kui_choices), or
 * 1.0's 36 bytes (then high_contrast is off); kui_get_choices always
 * gives the whole struct. */
int kui_set_choices(kui_ui *ui, const struct kui_choices *c);
/* The choices stored, or the defaults (dark, blue, 100%, Monday, dmy,
 * Celsius) if none were. Never NULL. */
const struct kui_choices *kui_get_choices(const kui_ui *ui);

/* 1.5 (TK9): is the window drawn in high contrast now (its theme is a
 * high-contrast one: the person's choice, kui_app_follow)? A view may
 * leave out decoration (a tinted card, a faint picture behind text); a
 * custom painter is given the theme and asks kui_theme_is_high_contrast. */
bool kui_high_contrast(const kui_ui *ui);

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
    KUI_BUTTON,         /* a push button (look_button's look); pressing sends
                           .msg with its .value                              */
    KUI_CUSTOM,         /* drawn by the program (struct kui_painter)          */
    /* TK2: parts that templates are made of (they can be used anywhere) */
    KUI_BOX,            /* a decorated box with no children (a knob, a swatch) */
    KUI_MARK,           /* a small drawn sign: .mark (check, dot, chevron ...) */
    /* TK2: controls - behaviour in the toolkit, look from a template */
    KUI_CHECKBOX,       /* .checked; pressing sends .msg with value !checked  */
    KUI_SWITCH,         /* the same, drawn as a switch                        */
    KUI_RADIO,          /* .checked; pressing sends .msg with value 1         */
    /* TK2b */
    KUI_IMAGE,          /* .image, scaled to fit, centred (a part may show the
                           control's: source KUI_SRC_IMAGE); .radius rounds
                           its corners (points; at most half its side)      */
    KUI_LINK,           /* text that acts: pressing sends .msg                */
    KUI_BADGE,          /* a count (the label) or a status (.variant); no input */
    KUI_PROGRESS,       /* .value of .min-.max; .warn_at, .danger_at levels   */
    KUI_SLIDER,         /* .value of .min-.max in .step; sends .msg with the
                           new value while dragged and for arrow keys         */
    KUI_SEGMENT,        /* one part of a segmented control (kui_segmented):
                           .checked; pressing sends .msg with value 1         */
    KUI_SPINNER,        /* busy: an arc turned to .value thousandths of a turn
                           (the program, or kui_run in TK3, moves it)         */
    /* TK2c: text. The program owns the text (the label it gives); each edit
       sends .msg with the new text, and the toolkit keeps the caret and the
       selection (kui_msg's text, value KUI_EDIT_...) */
    KUI_FIELD,          /* one line; .variant KUI_FIELD_SEARCH: a magnifier,
                           Esc clears; KUI_FIELD_BARE (1.12): no face or
                           edge; .placeholder; .max_length                  */
    KUI_PASSWORD,       /* one line of dots and a hold-to-show eye. System-
                           owned: never restyled, never in the meaning tree,
                           never copied out, wiped after use; agents can't
                           type into it                                       */
    KUI_TEXTAREA,       /* several lines (Enter makes one); scrolls           */
    KUI_SPINBOX,        /* .value of .min-.max in .step: typed (sent on Enter
                           or leaving it), the arrows, or its chevrons       */
    KUI_EDITOR,         /* a template part: draws its control's text, the
                           selection and the caret                          */
    /* TK2d: lists. A list holds .count items but its program describes only
       those in sight: kui_list() says which (struct kui_range) */
    KUI_LIST,           /* scrolls; one Tab stop; .value: the chosen index
                           (-1 none); keys send .msg with the new index      */
    KUI_ITEM,           /* a row (or tile) of a list: a row of the program's
                           elements; .value its index; .checked chosen      */
    KUI_HEADER,         /* a column header: .checked sorted by it,
                           .variant 1 descending; pressing sends .msg       */
    KUI_CELL,           /* a data grid's cell (a row of elements): lines
                           between cells; .checked the current one          */
    KUI_DISCLOSURE,     /* a tree's fold chevron: .checked open; pressing
                           sends .msg with value !checked                   */
    /* TK2e: pop-ups and bars */
    KUI_LAYER,          /* a pop-up above everything (kui_layer): a column,
                           placed by .anchor and .placement; .variant
                           KUI_LAYER_...; dismissed: .msg, KUI_WHAT_CLOSE    */
    KUI_MENU_ITEM,      /* a menu's row: label, .detail (a shortcut), .checked
                           (a check mark); .variant KUI_MENU_ITEM_SUBMENU
                           (a chevron) or _CHOICE (a drop-down's row)       */
    KUI_MENU_TITLE,     /* a menu bar's title: .checked while its menu is open */
    KUI_DROPDOWN,       /* the closed drop-down: the label is the value;
                           pressing sends .msg (the program opens its list)  */
    KUI_TAB,            /* .checked chosen; .variant KUI_TAB_PAGE: joins its
                           page (kui_tab_page); arrows choose               */
    KUI_NAV,            /* a sidebar's item: .checked "you are here"         */
    /* TK2f: layout and feedback */
    KUI_SPLITTER,       /* between two panes: .value is the size of the element
                           before it (points), dragged or keyed (.step, 10 if
                           0) within .min-.max (both 0: 0 to the room its
                           parent has); sends .msg with the new size.
                           .variant KUI_SPLIT_ROWS: panes above and below   */
    KUI_CRUMB,          /* a breadcrumb's step (kui_breadcrumb): .checked
                           the last one (bold); pressing sends .msg with
                           .value; .variant KUI_CRUMB_EDIT: the room beside
                           the crumbs, which asks to type a path            */
    /* TK2g: choosing values */
    KUI_CALENDAR,       /* a month of KUI_DAYs, 7 across (kui_calendar): one
                           Tab stop; .value the chosen date (YYYYMMDD, 0
                           none), .min the shown month's first day; arrows
                           (a day, a week), Page Up/Down (a month), Home/End
                           (the month's first and last day) send .msg with
                           the date they move to                            */
    KUI_DAY,            /* a day: .value its date, .checked chosen, .variant
                           KUI_DAY_... bits; pressing sends .msg (else its
                           calendar's) with the date                        */
    KUI_SWATCH,         /* a colour to choose (kui_colours): .background the
                           colour, .checked chosen; pressing sends .msg with
                           .value; arrows move between swatches             */
    /* TK3c */
    KUI_COMMAND,        /* a command of the window: no look and no room; its
                           .shortcut (or an agent's press) sends .msg with
                           .value. A window lists its commands each frame
                           (kui_command), so its keys work whatever menu is
                           open, and agents find them in the meaning tree   */
    /* TK4c: a share bar (Disks' partition map) */
    KUI_SHAREBAR,       /* its KUI_SHAREs side by side, each as wide as its
                           .share of them all and at least .item_width
                           points (0: 46; equal widths when that many don't
                           fit), .gap apart; the pixels rounding leaves go to
                           the widest. One Tab stop when it has a .msg;
                           .value the chosen share (its place, from 0; -1
                           none); Left/Right/Home/End and clicks send .msg
                           with the place they choose. With no shares it
                           shows free space and its .placeholder        */
    KUI_SHARE,          /* one share: a stack of the program's elements on
                           a face the toolkit draws (.variant
                           KUI_SHARE_FREE: hatched free space; else .color,
                           the accent if none, as a band on top and a tint,
                           and how full: .value of .max as a band along the
                           bottom, 0 .max none); .checked chosen (outlined).
                           Its content is cut at its edge                  */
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
    KUI_SIZE_TOKEN,     /* the theme's size token .value (KUI_S_...); like FIT,
                           it gives way when its parent has less room        */
};
struct kui_length {
    uint8_t  mode;
    uint16_t value;
};
#define KUI_FIT        ((struct kui_length){ .mode = KUI_SIZE_FIT, .value = 0 })
#define KUI_FIXED(pt)  ((struct kui_length){ .mode = KUI_SIZE_FIXED, .value = (uint16_t)(pt) })
#define KUI_GROW       ((struct kui_length){ .mode = KUI_SIZE_GROW, .value = 1 })
#define KUI_GROW_BY(w) ((struct kui_length){ .mode = KUI_SIZE_GROW, .value = (uint16_t)(w) })
#define KUI_SIZED(t)   ((struct kui_length){ .mode = KUI_SIZE_TOKEN, .value = (uint16_t)(t) })

/* Padding inside an element, in points. */
struct kui_edges {
    uint16_t left, top, right, bottom;
};
#define KUI_EDGES(n)       ((struct kui_edges){ .left = (n), .top = (n), .right = (n), .bottom = (n) })
#define KUI_EDGES_XY(x, y) ((struct kui_edges){ .left = (x), .top = (y), .right = (x), .bottom = (y) })

/* Where children sit when there is room left (.align_x, .align_y). */
enum kui_align { KUI_START = 0, KUI_CENTER, KUI_END };

/* A control's built-in variant (.variant): which built-in template it
 * gets. Buttons: */
enum kui_share_style {                  /* KUI_SHARE's .variant                */
    KUI_SHARE_USED = 0,                 /* a part of the whole                */
    KUI_SHARE_FREE,                     /* room nobody has: hatched           */
};
enum kui_layer_style {                  /* KUI_LAYER's .variant                */
    KUI_LAYER_MENU = 0,                 /* a flyout of menu items (also a
                                           right-click menu)                  */
    KUI_LAYER_LIST,                     /* a drop-down's open list            */
    KUI_LAYER_TOOLTIP,                  /* takes no input; never dismissed     */
    KUI_LAYER_DIALOG,                   /* modal: the page behind is dimmed and
                                           takes no input                     */
    KUI_LAYER_FLYOUT,                   /* a pop-up of the program's content (a
                                           date picker's calendar): 10-point
                                           corners, 12 points in; keys go to
                                           its calendar or list, else its
                                           first control; closed as a menu    */
    KUI_LAYER_TOAST,                    /* a notification (kui_toast): in the
                                           window's bottom-right corner unless
                                           placed AT; takes clicks (one sends
                                           it away: KUI_WHAT_CLOSE) but not the
                                           keyboard, and stays when the page
                                           behind is clicked                  */
};
enum kui_placement {
    KUI_PLACE_BELOW = 0,                /* under .anchor, its left edges lined up */
    KUI_PLACE_ABOVE,
    KUI_PLACE_RIGHT,                    /* beside it (a submenu)              */
    KUI_PLACE_OVER,                     /* over it (a drop-down's list)       */
    KUI_PLACE_AT,                       /* at .at_x, .at_y (a right-click menu,
                                           a tooltip at the pointer)          */
    KUI_PLACE_CENTER,                   /* in the window's middle (dialogs)   */
    KUI_PLACE_CORNER,                   /* the window's bottom-right corner,
                                           16 points in (toasts)              */
};
enum kui_menu_item_style {              /* KUI_MENU_ITEM's .variant            */
    KUI_MENU_ITEM_PLAIN = 0,
    KUI_MENU_ITEM_SUBMENU,              /* a chevron; Right opens it (a press) */
    KUI_MENU_ITEM_CHOICE,               /* a drop-down list's row: an accent
                                           bar marks the chosen one           */
};
enum kui_disclosure_style {            /* KUI_DISCLOSURE's .variant           */
    KUI_DISCLOSURE_PLAIN = 0,           /* a tree's chevron                   */
    KUI_DISCLOSURE_HEADER,              /* an expander's header: the chevron
                                           and the label, bold (kui_expander) */
};
enum kui_split_style {                  /* KUI_SPLITTER's .variant             */
    KUI_SPLIT_COLUMNS = 0,              /* panes side by side: a line down    */
    KUI_SPLIT_ROWS,                     /* panes one above the other          */
};
enum kui_crumb_style {                  /* KUI_CRUMB's .variant                */
    KUI_CRUMB_PLAIN = 0,
    KUI_CRUMB_EDIT,                     /* no face: the room after the crumbs */
};
enum kui_tab_style {                    /* KUI_TAB's .variant                  */
    KUI_TAB_PLAIN = 0,                  /* switches a view (DEFAULT_LOOK A)   */
    KUI_TAB_PAGE,                       /* joins the page below (B)           */
};
enum kui_list_style {                   /* KUI_LIST's .variant                 */
    KUI_LIST_ROWS = 0,                  /* rows (a list, a table, a tree)     */
    KUI_LIST_GRID,                      /* rows of cells with lines between   */
    KUI_LIST_TILES,                     /* tiles, as many across as fit       */
};
enum kui_day_bits {                     /* KUI_DAY's .variant (any together)   */
    KUI_DAY_TODAY   = 1,                /* an accent circle, bold white       */
    KUI_DAY_OUTSIDE = 2,                /* another month's: the third grey    */
    KUI_DAY_MARKED  = 4,                /* events: a dot under the number     */
    KUI_DAY_WEEKEND = 8,                /* a step fainter                     */
};
enum kui_spin_style {                   /* KUI_SPINBOX's .variant              */
    KUI_SPIN_NUMBER = 0,
    KUI_SPIN_TIME,                      /* the time picker (DEFAULT_LOOK batch 5):
                                           .value is minutes after midnight,
                                           shown and typed as 24-hour "14:30"
                                           ("1430" and "9" work too); 0-1439
                                           unless .min/.max say otherwise    */
};
enum kui_field_style {                  /* KUI_FIELD's .variant                */
    KUI_FIELD_PLAIN = 0,
    KUI_FIELD_SEARCH,                   /* a magnifier at the left; Esc clears */
    KUI_FIELD_BARE,                     /* 1.12: no face, no edge, no lines -
                                           the text on its parent's ground (the
                                           Run box); high contrast still rings
                                           it while focused                  */
};
enum kui_badge_style {                  /* KUI_BADGE's .variant                */
    KUI_BADGE_COUNT = 0,                /* the label in an accent pill        */
    KUI_BADGE_INFO,                     /* round badges with a sign           */
    KUI_BADGE_WARNING,
    KUI_BADGE_ERROR,
    KUI_BADGE_QUESTION,
};
enum kui_button_style {
    KUI_BUTTON_NORMAL = 0,
    KUI_BUTTON_PRIMARY,                 /* the accent: the window's main action */
    KUI_BUTTON_DANGER,                  /* red: deleting, erasing             */
    KUI_BUTTON_FLAT,                    /* no face until hovered (tool bars)  */
    KUI_BUTTON_ICON,                    /* square and flat; shows .mark or .image */
    KUI_BUTTON_TOOL,                    /* a tool bar's (TK4c): flat, its .mark
                                           or .image (16 points) before the
                                           label. The image is a shape: its
                                           opacity drawn in the button's .color
                                           (none: the text colour; disabled:
                                           the disabled one), the label not */
};

/* Flags (.flags). */
#define KUI_DISABLED   (1u << 0)        /* shown dimmed; no input; no actions */
#define KUI_WRAP       (1u << 1)        /* text: wrap to the width it is given */
#define KUI_CLIP       (1u << 2)        /* a container: cut children at its edge */
#define KUI_FOCUSABLE  (1u << 3)        /* a custom element takes the keyboard */
#define KUI_MULTI      (1u << 4)        /* a list: several items can be chosen
                                           (TK3c; see "several at once")      */
#define KUI_TRACK      (1u << 5)        /* a custom element with a .msg follows
                                           the pointer itself (TK4): moves,
                                           presses (with double-clicks),
                                           drags, releases and the wheel come
                                           as messages (KUI_WHAT_HOVER ...)  */
#define KUI_PERSON_ONLY (1u << 6)       /* TK8a: agents can't act on it, nor on
                                           anything inside it (a delete, a
                                           payment, a setting that widens what
                                           agents may do); the meaning tree
                                           says for=person                   */
#define KUI_RAW_KEYS   (1u << 7)        /* 1.1 (TK7): a focusable custom element
                                           with a .msg takes the keyboard raw.
                                           While it has the keys and no menu,
                                           dialog or other layer does, every
                                           key event reaches update as the
                                           platform delivered it (on Kovalen a
                                           struct input_event; KUI_WHAT_RAW_KEY,
                                           kui_msg.raw): no focus moves with
                                           Tab, no access keys, no shortcuts,
                                           no undo, and no focus ring (its own
                                           cursor shows it has the keys). For a
                                           terminal; the program
                                           offers its own keys to get out (a
                                           tab switch, a menu key). Only the
                                           person's keys: agents act through
                                           kui_act, never through this */
#define KUI_TELL_SIZE  (1u << 8)        /* 1.1 (TK7): a custom element with a
                                           .msg hears its laid-out size
                                           (KUI_WHAT_SIZE) */
#define KUI_ASKS_MENU  (1u << 9)        /* 1.1 (TK7): a control with a .msg (a
                                           table's header, a button) asks for
                                           a menu about itself, as a list's
                                           item does: a right-click on it, the
                                           Menu key or Shift+F10 while it has
                                           the keys, or kui_act MENU send its
                                           .msg with KUI_WHAT_MENU (.value its
                                           .value; .x, .y in the window). Task
                                           Manager's column chooser */
#define KUI_ARROWS_OUT (1u << 10)       /* 1.1 (TK7): a list (not a several-at-
                                           once one) leaves the plain arrow
                                           keys and Space to the program
                                           (keys_msg): a player whose arrows
                                           seek and set the volume. PgUp,
                                           PgDn, Home, End and Enter, and the
                                           pointer, still work the list.
                                           Music's song table */
#define KUI_DRAG_ITEMS (1u << 11)       /* 1.1 (TK7): a list whose items are
                                           dragged (Files): an item pressed and
                                           moved 6 points with the button held
                                           sends the list's .msg with
                                           KUI_WHAT_DRAG (.value the item, .x
                                           .y where the press was, in the
                                           window, .modifiers at the press),
                                           and the press ends there (its
                                           release chooses nothing). And the
                                           list's empty room takes the pointer:
                                           a click there sends KUI_WHAT_PRESS
                                           with .value -1 (the list takes the
                                           keys), a right-click KUI_WHAT_MENU
                                           with .value -1 (a menu about the
                                           folder, not an item). Only the
                                           person's pointer: an agent's
                                           kui_act never drags */
#define KUI_SIDEWAYS_WHEEL (1u << 12)   /* 1.1 (TK7): a KUI_TRACK element that
                                           also hears a sideways wheel
                                           (KUI_WHAT_WHEEL, .last
                                           KUI_WHEEL_SIDEWAYS). Without it a
                                           sideways wheel never reaches the
                                           element (1.0 programs don't read
                                           .last). Notepad's text */
#define KUI_ALL_BUTTONS (1u << 13)      /* 1.3: a KUI_TRACK element follows the
                                           right and middle buttons too: each
                                           sends KUI_WHAT_DOWN, _DRAG and _UP
                                           as the left does, kui_msg.button
                                           saying which (1 left, 2 middle, 3
                                           right; .modifiers the press's). The
                                           first button down owns the drag:
                                           another pressed or let go while it
                                           is held sends nothing. A right
                                           press and release that didn't move
                                           (6 points) then also sends
                                           KUI_WHAT_MENU, as a right-click
                                           does without the flag (after the
                                           UP, not at the press); the middle
                                           button sends these instead of
                                           KUI_WHAT_MIDDLE. Without the flag
                                           nothing changes. Paint's canvas:
                                           right-drag draws in colour 2,
                                           middle-drag pans */
#define KUI_CONTENT_COLORS (1u << 14)   /* 1.5 (TK9): the colours this element
                                           is given (.background, .border,
                                           .color, its setters') are content,
                                           not decoration - a paint program's
                                           colour wells, a legend's sample -
                                           so high contrast keeps them, as it
                                           keeps pictures. Everything else an
                                           app colours gives way there to the
                                           theme (TOOLKIT.md "Built in 1.5") */
#define KUI_WHEEL_PASSES (1u << 15)    /* 1.6 (24 December 2026): a KUI_TRACK
                                           element that leaves the wheel to the
                                           scroll box or list around it (moves,
                                           presses and drags stay its own): a
                                           row's drag handle over all of a list
                                           row - Music's queue - must not stop
                                           the list scrolling under the
                                           pointer */
#define KUI_FLAG_MASK  0x7Fu         /* 1.0's flags                        */
#define KUI_FLAGS_KNOWN 0xFFFFu      /* 1.6: every flag kui knows          */

/* The marks a KUI_MARK draws (.mark), scaled to its rectangle. */
enum kui_mark {
    KUI_MARK_NONE = 0,
    KUI_MARK_CHECK,                     /* a check mark                       */
    KUI_MARK_DOT,                       /* a filled circle, as big as fits    */
    KUI_MARK_CHEVRON_DOWN,
    KUI_MARK_CHEVRON_RIGHT,
    KUI_MARK_CROSS,                     /* an x (close)                       */
    KUI_MARK_RING,                      /* a circle's outline                 */
    KUI_MARK_ARC,                       /* a third of a ring, turned by the
                                           control's .value (thousandths)     */
    KUI_MARK_CHEVRON_UP,
    KUI_MARK_SEARCH,                    /* a magnifying glass                 */
    KUI_MARK_EYE,                       /* an eye (show the password)         */
    KUI_MARK_GRIP,                      /* three dots along the longer side
                                           (a splitter's grip)                */
    KUI_MARK_CHEVRON_LEFT,
    KUI_MARK_CALENDAR,                  /* a page of a calendar (a date picker) */
    KUI_MARK_HALO,                      /* a 2-point ring, as big as fits (a
                                           chosen swatch)                     */
    KUI_MARK_PLUS,                      /* 1.1 (TK7): a + (a new tab)         */
    KUI_MARK_CLOCK,                     /* 1.10: a clock face (a recent entry) */
    /* 1.11: the line icons of menus and tool rows (cut, copy, ...). They
     * keep their size (14 points) whatever their box, like the check. */
    KUI_MARK_CUT,                       /* scissors                           */
    KUI_MARK_COPY,                      /* two pages                          */
    KUI_MARK_PASTE,                     /* a clipboard                        */
    KUI_MARK_RENAME,                    /* a text box and its caret           */
    KUI_MARK_TRASH,                     /* a bin                              */
    KUI_MARK_OPEN,                      /* a box and an arrow out of it       */
    KUI_MARK_LIST,                      /* three rows (open with: a choice)   */
    KUI_MARK_ARCHIVE,                   /* a box with a zip down it           */
    KUI_MARK_PATH,                      /* a box with slashes (a path)        */
    KUI_MARK_PROPERTIES,                /* a page of lines                    */
    KUI_MARK_SHORTCUT,                  /* a tile and its curved arrow        */
    KUI_MARK_DESKTOP,                   /* a screen on its stand              */
    KUI_MARK_STAR,                      /* a five-pointed star's outline      */
    KUI_MARK_GRID,                      /* four squares (a view)              */
    KUI_MARK_SORT,                      /* an arrow up and an arrow down      */
    KUI_MARK_REFRESH,                   /* a ring nearly closed, an arrowhead */
    KUI_MARK_UNDO,                      /* a curve back, an arrowhead         */
    KUI_MARK_NEW,                       /* a + in a ring                      */
    KUI_MARK_APPS,                      /* four rings (apps)                  */
    KUI_MARK_GEAR,                      /* a cog (settings)                   */
    KUI_MARK_TERMINAL,                  /* a window with a prompt             */
    KUI_MARK_FOLDER,                    /* a folder's outline                 */
    KUI_MARK_FILE,                      /* a page with a turned corner        */
    KUI_MARK_TRANSFERS,                 /* 1.12: two arrows, one each way (the
                                           panel's Transfers item)            */
    KUI_MARK_COUNT
};

/* 1.11: draw a mark into any surface (a program's own drawing, the
 * desktop's menus): centred in `box`, `color` 0xAARRGGBB, at `scale`
 * percent (100 to 400; others are clamped). Nothing for a bad mark. */
void kui_mark_draw(struct gfx_surface *s, struct gfx_rect box, enum kui_mark which,
                   uint32_t color, uint32_t scale);

/* ------------------------------------------------- styles and states -- */

/* The states a control is in. A style's setters and a template's parts
 * say which states they apply in; the toolkit works out the state. */
#define KUI_ST_HOT       (1u << 0)      /* the pointer is over it             */
#define KUI_ST_PRESSED   (1u << 1)      /* held down, with the pointer on it  */
#define KUI_ST_FOCUSED   (1u << 2)      /* it has the keyboard                */
#define KUI_ST_DISABLED  (1u << 3)
#define KUI_ST_CHECKED   (1u << 4)      /* a check box, switch or radio: on   */
#define KUI_ST_WARNING   (1u << 5)      /* a progress bar at .warn_at or more */
#define KUI_ST_DANGER    (1u << 6)      /* ... at .danger_at or more          */
#define KUI_ST_OVER      (1u << 7)      /* a part with an action (KUI_PART_UP
                                           ...): the pointer is over IT       */
#define KUI_ST_EMPTY     (1u << 8)      /* a text control with no text        */
#define KUI_ST_AWAY      (1u << 9)      /* the window doesn't have the keyboard */
#define KUI_ST_TODAY     (1u << 10)     /* a day: KUI_DAY_TODAY               */
#define KUI_ST_OUTSIDE   (1u << 11)     /* a day: KUI_DAY_OUTSIDE             */
#define KUI_ST_MARKED    (1u << 12)     /* a day: KUI_DAY_MARKED              */
#define KUI_ST_WEEKEND   (1u << 13)     /* a day: KUI_DAY_WEEKEND             */

/* What a setter sets. Only how things look, never where they are: a state
 * change redraws, it never moves anything. */
enum kui_prop {
    KUI_PR_BACKGROUND = 1,              /* a face (containers, boxes, custom) */
    KUI_PR_BORDER,                      /* a 1-pixel edge                     */
    KUI_PR_COLOR,                       /* text and marks                     */
    KUI_PR_RADIUS,                      /* corners                            */
    KUI_PR_FONT,                        /* text                               */
    KUI_PR_VISIBLE,                     /* drawn or not (its room stays)      */
    KUI_PROP_COUNT
};
#define KUI_PROP_BIT(p) (1u << (p))

/* A setter's value. */
enum kui_value_kind {
    KUI_V_TOKEN = 1,                    /* a colour token (KUI_C_...)          */
    KUI_V_TOKEN_ALPHA,                  /* a colour token with its opacity
                                           replaced: value = token | alpha << 16 */
    KUI_V_ARGB,                         /* a fixed colour, 0xAARRGGBB; 0 clears */
    KUI_V_POINTS,                       /* a size in points                   */
    KUI_V_SIZE,                         /* a size token (KUI_S_...)           */
    KUI_V_FONT,                         /* a font token (KUI_F_...)           */
    KUI_V_BOOL,                         /* 0 or 1                             */
    KUI_V_MIX,                          /* two colour tokens mixed: value = a |
                                           b << 8 | amount << 16 (gfx_mix(a, b,
                                           amount): 0 all a, 255 all b)       */
};

/* "In these states, this property is this value." Applies when the state
 * has every bit of `when` and none of `unless`; later setters win. */
struct kui_setter {
    uint16_t when, unless;              /* KUI_ST_...                         */
    uint8_t  prop;                      /* enum kui_prop                      */
    uint8_t  kind;                      /* enum kui_value_kind                */
    uint32_t value;
};
#define KUI_SET(w, u, p, k, v) { .when = (w), .unless = (u), .prop = (p), .kind = (k), .value = (v) }
#define KUI_SET_TOKEN(w, p, t)  KUI_SET((w), 0, (p), KUI_V_TOKEN, (t))
#define KUI_SET_ARGB(w, p, c)   KUI_SET((w), 0, (p), KUI_V_ARGB, (c))


/* A custom element's drawing: called with a surface clipped to the
 * element, its rectangle in that surface, and the theme. `version` is the
 * program's count of changes to what it draws: when it changes, the
 * element is redrawn even if nothing else did. */
/* For painters: the font of a token in `theme` at `scale` (what the
 * toolkit itself draws that token's text with), and a token's colour.
 * A painter that uses these follows the person's theme, accent, text
 * size and scale (K481). */
const struct gfx_font *kui_theme_font(const struct kui_theme *theme, enum kui_font_token f,
                                      uint32_t scale);
uint32_t kui_theme_color(const struct kui_theme *theme, enum kui_color_token c);
/* Points to pixels for a painter: (points * scale + 50) / 100, as kui_px. */
int32_t kui_scaled(int32_t points, uint32_t scale);

struct kui_painter {
    void   (*paint)(void *user, struct gfx_surface *s, struct gfx_rect r,
                    const struct kui_theme *theme, uint32_t scale);
    void    *user;
    uint64_t version;
    /* TK4: instead of paint, for a custom control that looks different
     * when the pointer is on it or presses it: `state` is its KUI_ST_...
     * bits (hot, pressed, focused, disabled), and it is redrawn when they
     * change. */
    void   (*paint_state)(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *theme, uint32_t scale, uint32_t state);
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
    uint16_t          gap;              /* points between children (a list:
                                           between its items, TK4c; 1.1:
                                           tiles across as well as down)     */
    uint8_t           align_x, align_y; /* enum kui_align                     */
    uint8_t           columns;          /* KUI_GRID: 0 or 1 is one column     */
    uint8_t           variant;          /* a control's built-in look: KUI_BUTTON
                                           enum kui_button_style              */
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
    /* TK2 */
    bool              checked;          /* KUI_CHECKBOX, KUI_SWITCH, KUI_RADIO */
    uint8_t           mark;             /* KUI_MARK: enum kui_mark            */
    const struct kui_setter *setters;   /* this element's own style, by state */
    uint32_t          setter_count;
    const char       *classes;          /* style classes, space-separated,
                                           later ones win (kui_class_add)     */
    uint32_t          template_id;      /* a control: kui_template_add's id;
                                           0: the built-in one                */
    /* TK2b */
    int32_t           value, min, max;  /* progress, slider, spinner          */
    int32_t           step;             /* slider: 0 is 1                     */
    int32_t           warn_at, danger_at; /* progress: levels; 0 none          */
    const struct gfx_surface *image;    /* KUI_IMAGE, an icon button: kept by
                                           the program until the next frame
                                           is painted                         */
    uint64_t          image_version;    /* change it when the pixels change   */
    /* TK2c */
    const char       *placeholder;      /* shown grey while a text is empty   */
    uint32_t          max_length;       /* bytes; 0: 4096 (a text area:
                                           65536); at most KUI_TEXT_MAX      */
    /* TK2d */
    uint32_t          count;            /* KUI_LIST: its items                */
    uint16_t          item_height;      /* KUI_LIST: points; 0 the row-height
                                           token (tiles: 100)                 */
    uint16_t          item_width;       /* KUI_LIST tiles: points (0: 104)    */
    uint8_t           level;            /* KUI_ITEM in a tree: 18-point indents */
    /* TK2e */
    uint8_t           placement;        /* KUI_LAYER: enum kui_placement      */
    kui_id            anchor;           /* KUI_LAYER: placed by this element  */
    int32_t           at_x, at_y;       /* KUI_PLACE_AT: pixels in the window */
    const char       *detail;           /* a menu item's shortcut (copied);
                                           1.1: a nav item's too, for its
                                           template's DETAIL part (a count)  */
    /* TK3c */
    const char       *tooltip;          /* shown after the pointer rests on it
                                           half a second (copied; at most 512
                                           bytes are shown)                  */
    uint32_t          shortcut;         /* KUI_SHORTCUT(mods, key): the window's
                                           key that presses it (0: none)     */
    /* TK4 */
    uint16_t          font_size;        /* points: the .font token's style at
                                           this size (0: the token's size;
                                           at most 200)                      */
    /* TK4c */
    uint64_t          share;            /* KUI_SHARE: its size, any unit (0
                                           counts as 1)                      */
    /* 1.1 (TK7) */
    uint8_t           cursor;           /* the pointer's shape over it while
                                           it takes the pointer (a control, a
                                           list's item, a custom element with
                                           a msg; enum kui_cursor); 0, the
                                           arrow: the toolkit's own (a text
                                           box's I-beam, a splitter's arrows) */
    /* 1.1 (TK7): a custom element whose painter's version changed and
     * nothing else (not its place, size or state): only these parts of it
     * are drawn again (pixels, from its top-left), not all of it - a
     * terminal's changed rows. The painter is then called with the
     * surface clipped to each part, and draws what it shows there now.
     * kui copies them (at most KUI_CHANGED_MAX in a frame; past that, or
     * NULL or 0, the whole element is drawn). */
    const struct gfx_rect *changed;
    uint32_t          changed_count;
};
#define KUI_CHANGED_MAX 256             /* changed parts kept in one frame    */
/* A shortcut: modifiers (KUI_MOD_...) and a key (KUI_KEY_... or 'a'-'z';
 * audit 15: also '0'-'9', '=', '+', '-', ',' - these and the letters need
 * Ctrl or Alt; named "Ctrl+1", "Ctrl+Plus", "Ctrl+Minus", "Ctrl+=",
 * "Ctrl+,"). */
#define KUI_SHORTCUT(mods, key) ((uint32_t)(mods) << 16 | (uint32_t)(key))
/* A shortcut as people read it ("Ctrl+Shift+S", "F5", "Delete"; a menu
 * item's .detail), into out (at least 32 bytes): its length, or 0 for a
 * shortcut that isn't one. */
size_t kui_shortcut_name(uint32_t shortcut, char *out, size_t size);
/* ... and back (the same words, any case; "Ctrl+L"): true and *out. */
bool kui_shortcut_parse(const char *text, size_t length, uint32_t *out);
#define KUI_FONT(t) ((uint8_t)((t) + 1))

/* ---------------------------------------------------------- templates -- */

/* What a template part's text shows. */
enum kui_text_source {
    KUI_SRC_NONE = 0,                   /* its own .text (none: empty)        */
    KUI_SRC_LABEL,                      /* the control's label                */
    KUI_SRC_TEXT,                       /* the part's own .text               */
    KUI_SRC_DETAIL,                     /* the control's .detail (a shortcut) */
};
/* What a mark or image part shows (.show). */
#define KUI_SHOW_MARK   (1u << 0)       /* a MARK part: the control's .mark   */
#define KUI_SHOW_IMAGE  (1u << 1)       /* an IMAGE part: the control's .image */

/* How a part follows the control's .value (.fill). */
enum kui_fill {
    KUI_FILL_NONE = 0,
    KUI_FILL_VALUE,                     /* as wide as the value's share of its
                                           parent (a progress bar's fill)    */
    KUI_FILL_POSITION,                  /* placed along its parent by the value
                                           (a slider's knob)                  */
};

/* Part flags. */
#define KUI_PART_RING  (1u << 0)        /* the focus ring goes round this part
                                           (none flagged: round the control)  */
#define KUI_PART_UP     (1u << 1)       /* pressing it: a spin box's step up  */
#define KUI_PART_DOWN   (1u << 2)       /* ... and down                       */
#define KUI_PART_REVEAL (1u << 3)       /* holding it: a password shows      */
#define KUI_PART_NO_RING (1u << 4)      /* the root of a template that shows
                                           its focus itself (a text box's
                                           accent line: DEFAULT_LOOK batch 1) */

/* One part of a template: an element (ROW, COLUMN, STACK, GRID, TEXT, BOX,
 * MARK) with its properties, in the tree's order; `depth` 0 is the root
 * (exactly one), a child is one deeper than its parent. */
struct kui_part {
    uint8_t  kind;                      /* enum kui_kind                      */
    uint8_t  depth;
    uint8_t  source;                    /* KUI_TEXT: enum kui_text_source     */
    uint8_t  flags;                     /* KUI_PART_...                       */
    uint32_t bind;                      /* KUI_PROP_BIT(...): properties the
                                           control's own style sets here      */
    uint8_t  fill;                      /* enum kui_fill                      */
    uint8_t  show;                      /* KUI_SHOW_...                       */
    const char *text;                   /* KUI_SRC_TEXT: at most 63 bytes     */
    struct kui_props props;             /* layout and the look in no state;
                                           key, msg, name, painter, template
                                           and classes are not used           */
    const struct kui_setter *setters;   /* the look by state                  */
    uint32_t setter_count;
};

/* A template: the tree a control shows. The control keeps its behaviour
 * (pointer, keys, messages, meaning tree, the focus ring); only the
 * tree changes (TOOLKIT.md section 6b). */
struct kui_template {
    uint32_t size;                      /* sizeof(struct kui_template)        */
    const char *name;                   /* for messages and the designer      */
    const struct kui_part *parts;
    uint32_t part_count;                /* 1 to KUI_TEMPLATE_PARTS            */
};
#define KUI_TEMPLATE_PARTS    64
#define KUI_TEMPLATE_SETTERS  32        /* per part                           */
#define KUI_MAX_TEMPLATES     256
#define KUI_MAX_CLASSES       256
#define KUI_MAX_LAYOUTS       32        /* layout files installed in one ui    */
#define KUI_CLASS_SETTERS     64
#define KUI_ELEMENT_CLASSES   4         /* classes one element can list        */
#define KUI_CLASS_NAME        32        /* bytes, with the NUL                 */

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
 * custom element. A control (button, check box, switch, radio) is drawn
 * by its template: the toolkit adds the template's parts under it. */
void kui_text_n(kui_ui *ui, const struct kui_props *p, const char *text, size_t length);
void kui_button_n(kui_ui *ui, const struct kui_props *p, const char *label, size_t length);
void kui_custom_p(kui_ui *ui, const struct kui_props *p);
/* A command of the window (TK3c): kui_command(ui, KUI_KEY("save"),
 * .name = "Save", .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 's'), .msg = SAVE).
 * Its shortcut works whatever is open (inside a dialog only the dialog's
 * own), agents press it (kui_act), and the meaning tree lists it. A menu
 * item showing the same keys (.detail = kui_shortcut_name's) needs no
 * .shortcut of its own. */
void kui_command_p(kui_ui *ui, const struct kui_props *p);
#define kui_command(ui, ...) kui_command_p((ui), KUI_P(__VA_ARGS__))
void kui_control_n(kui_ui *ui, enum kui_kind kind, const struct kui_props *p,
                   const char *label, size_t length);
void kui_box_p(kui_ui *ui, const struct kui_props *p);
void kui_mark_p(kui_ui *ui, const struct kui_props *p);
void kui_image_p(kui_ui *ui, const struct kui_props *p);
/* An info bar (DEFAULT_LOOK batch 8: Calendar's banner): a band of the
 * status colour mixed into the window's, a line above, the message, and a
 * close button sending close_msg (none if 0). `status` is a colour token:
 * KUI_C_WARNING, KUI_C_DANGER, KUI_C_GOOD or KUI_C_ACCENT (information). */
void kui_infobar(kui_ui *ui, uint64_t key, enum kui_color_token status, const char *message,
                 uint32_t close_msg);
/* TK2f (DEFAULT_LOOK batches 3, 6, 7, 8): containers and feedback.
 *
 * A group box: the title above as a caption (Sans 11, the third grey,
 * capitals), then a card holding the block's content; p's key and sizes
 * are the whole box's. Close with kui_group_close (kui_group does). */
void kui_group_open(kui_ui *ui, const struct kui_props *p, const char *title);
void kui_group_close(kui_ui *ui);
/* An expander (System Monitor's groups): a header (a KUI_DISCLOSURE of
 * variant HEADER: the chevron and the label, bold; pressing sends p's
 * .msg with the open state it asks for) and, when `open`, the content
 * indented under it. Returns `open`: kui_expander describes the content
 * only then. p's key, sizes and .name are the whole expander's. */
bool kui_expander_open(kui_ui *ui, const struct kui_props *p, const char *label, bool open);
void kui_expander_close(kui_ui *ui, bool open);
/* A breadcrumb path (B: bare crumbs with a chevron between, the last one
 * bold). Pressing crumb i sends msg with value i. When edit_msg is not 0
 * the room after the crumbs sends it, as does Ctrl+L: the program then
 * shows a text box for the path in the breadcrumb's place. At most 64
 * crumbs (-E2BIG). */
void kui_breadcrumb(kui_ui *ui, uint64_t key, const char *const *crumbs, uint32_t count,
                    uint32_t msg, uint32_t edit_msg);
/* An empty page (Files' "This folder is empty"): a big grey sign (p's
 * .image, else its .mark, 56 points) a third of the way down, the title
 * (semibold, the secondary grey) and a hint under it (the third grey).
 * It fills its parent. */
void kui_empty_p(kui_ui *ui, const struct kui_props *p, const char *title, const char *hint);
/* A notification toast: a layer (KUI_LAYER_TOAST) with the sign at the
 * left (p's .image, else its .mark in the accent), the title bold, the
 * time at the top right (Sans 11), the body under it in the secondary
 * grey. A click on it sends p's .msg with KUI_WHAT_CLOSE. 300 to 360
 * points wide. */
void kui_toast_p(kui_ui *ui, const struct kui_props *p, const char *title, const char *body,
                 const char *time);
/* TK2g (DEFAULT_LOOK batch 5): choosing values.
 *
 * Dates are YYYYMMDD numbers (20261216), years 1 to 9999; weeks start on
 * Monday (as calendar.h). These helpers do the arithmetic: */
bool    kui_date_valid(int32_t date);
/* The date `days` later (or earlier), or 0 outside years 1-9999. */
int32_t kui_date_add_days(int32_t date, int32_t days);
/* The same day `months` later (the month's last day if it has fewer), or 0. */
int32_t kui_date_add_months(int32_t date, int32_t months);
/* "2026-12-16" <-> 20261216: parse is false for anything else (and leaves
 * *date); format writes 10 characters and a NUL ("" for a bad date). */
bool    kui_date_parse(const char *text, size_t length, int32_t *date);
void    kui_date_format(int32_t date, char out[11]);

/* A month to show (kui_calendar). */
struct kui_month {
    uint32_t size;                      /* sizeof(struct kui_month)           */
    int32_t  year, month;               /* the month shown (1-12)             */
    int32_t  chosen;                    /* the chosen date, or 0              */
    int32_t  today;                     /* today's date, or 0 (not marked)    */
    uint32_t marked;                    /* bit d-1: day d has events (a dot)  */
};
/* The calendar (A, the taskbar's): the month's name bold with < > (they
 * send month_msg with -1 or 1), the weekday initials, then 6 weeks of
 * 38 x 30 cells: today a solid accent circle, the chosen day a faint
 * one, other months' days grey, a dot under marked days. Choosing a day
 * (pointer, keys, an agent) sends msg with its date. -EINVAL for a bad
 * month (none is drawn). */
void kui_calendar(kui_ui *ui, uint64_t key, const struct kui_month *month, uint32_t msg,
                  uint32_t month_msg);
/* The date picker (A): a text box for the date as YYYY-MM-DD (p's .msg
 * gets its edits; the program owns the text) and a calendar button that
 * sends open_msg; p's .checked says the calendar is open. Returns the
 * picker's id: the program anchors its KUI_LAYER_FLYOUT with the
 * calendar there (.placement KUI_PLACE_ABOVE). */
kui_id kui_date_picker_p(kui_ui *ui, const struct kui_props *p, const char *text,
                         uint32_t open_msg);
#define kui_date_picker(ui, text, open_msg, ...) \
    kui_date_picker_p((ui), KUI_P(__VA_ARGS__), (text), (open_msg))
/* The colour picker (B): round swatches (colours as 0xAARRGGBB), the
 * chosen one ringed; choosing sends msg with the index. When more_msg is
 * not 0 a "More colours..." link sends it: the program shows its colour
 * dialog (the system's comes with TK5). At most 64 colours (-E2BIG). */
void kui_colours(kui_ui *ui, uint64_t key, const uint32_t *colours, uint32_t count,
                 int32_t chosen, uint32_t msg, uint32_t more_msg);
/* printf-style text (a C convenience over kui_text_n). */
void kui_textf(kui_ui *ui, const struct kui_props *p, const char *format, ...)
    __attribute__((format(printf, 3, 4)));
/* Lay out, compare with the last frame, and collect what to redraw.
 * 0, or the first problem in the description: -E2BIG (too many elements
 * or too deep), -ENOSPC (text space), -EEXIST (an id twice), -EINVAL (a
 * close without an open, a leaf where a container was expected, a frame
 * not begun, an open left unclosed), -ENOENT (an unknown style class or
 * template id: the element is drawn without it). The frame is usable
 * either way. */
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
#define kui_box(ui, ...)           kui_box_p((ui), KUI_P(__VA_ARGS__))
#define kui_mark(ui, ...)          kui_mark_p((ui), KUI_P(__VA_ARGS__))
#define kui_checkbox(ui, label, ...) \
    kui_control_n((ui), KUI_CHECKBOX, KUI_P(__VA_ARGS__), (label), kui__len(label))
#define kui_switch(ui, label, ...) \
    kui_control_n((ui), KUI_SWITCH, KUI_P(__VA_ARGS__), (label), kui__len(label))
#define kui_radio(ui, label, ...) \
    kui_control_n((ui), KUI_RADIO, KUI_P(__VA_ARGS__), (label), kui__len(label))
#define kui_link(ui, label, ...) \
    kui_control_n((ui), KUI_LINK, KUI_P(__VA_ARGS__), (label), kui__len(label))
#define kui_badge(ui, label, ...) \
    kui_control_n((ui), KUI_BADGE, KUI_P(__VA_ARGS__), (label), kui__len(label))
#define kui_segment(ui, label, ...) \
    kui_control_n((ui), KUI_SEGMENT, KUI_P(__VA_ARGS__), (label), kui__len(label))
#define kui_progress(ui, ...) kui_control_n((ui), KUI_PROGRESS, KUI_P(__VA_ARGS__), NULL, 0)
#define kui_slider(ui, ...)   kui_control_n((ui), KUI_SLIDER, KUI_P(__VA_ARGS__), NULL, 0)
#define kui_spinner(ui, ...)  kui_control_n((ui), KUI_SPINNER, KUI_P(__VA_ARGS__), NULL, 0)
#define kui_image(ui, ...)    kui_image_p((ui), KUI_P(__VA_ARGS__))
/* Text controls: the text is the program's (its state), passed each frame */
#define kui_field(ui, text, ...) \
    kui_control_n((ui), KUI_FIELD, KUI_P(__VA_ARGS__), (text), kui__len(text))
#define kui_password(ui, text, ...) \
    kui_control_n((ui), KUI_PASSWORD, KUI_P(__VA_ARGS__), (text), kui__len(text))
#define kui_textarea(ui, text, ...) \
    kui_control_n((ui), KUI_TEXTAREA, KUI_P(__VA_ARGS__), (text), kui__len(text))
#define kui_spinbox(ui, ...)  kui_control_n((ui), KUI_SPINBOX, KUI_P(__VA_ARGS__), NULL, 0)

/* Which items of a list to describe: [first, first + count). */
struct kui_range {
    uint32_t first, count;
};
/* Open a list (close it with kui_close): the items in sight, worked out
 * from where it was scrolled and how big it was in the last frame. The
 * program describes exactly those, each a kui_item with .value its index
 * (and a key: KUI_KEY_N("item", index)). Items are a fixed height. */
struct kui_range kui_list_open(kui_ui *ui, const struct kui_props *p);
/*     struct kui_range in;
 *     kui_list(ui, in, .count = n, .value = chosen, .msg = MSG_PICK)
 *         for (uint32_t i = in.first; i < in.first + in.count; i++)
 *             kui_item(ui, .value = i, KUI_KEY_N("item", i), .checked = i == chosen)
 *                 kui_text(ui, names[i]);                                 */
#define kui_list(ui, range, ...)                                               \
    for (int KUI__CAT(kui_once_, __LINE__) = ((range) = kui_list_open((ui), KUI_P(__VA_ARGS__)), 0); \
         !KUI__CAT(kui_once_, __LINE__); KUI__CAT(kui_once_, __LINE__) = 1, kui_close(ui))
#define kui_item(ui, ...)     KUI__BLOCK(ui, KUI_ITEM, __VA_ARGS__)
#define kui_cell(ui, ...)     KUI__BLOCK(ui, KUI_CELL, __VA_ARGS__)
#define kui_header(ui, label, ...) \
    kui_control_n((ui), KUI_HEADER, KUI_P(__VA_ARGS__), (label), kui__len(label))
#define kui_disclosure(ui, ...) kui_control_n((ui), KUI_DISCLOSURE, KUI_P(__VA_ARGS__), NULL, 0)

/* Layers: pop-ups above everything else, wherever they are described (a
 * layer's parent is always the window). Kept within the window: one that
 * would leave it is moved back in (flipped above its anchor if there is
 * no room below). Close with kui_close. */
void kui_layer_open(kui_ui *ui, const struct kui_props *p);
#define kui_layer(ui, ...)    KUI__BLOCK(ui, KUI_LAYER, __VA_ARGS__)
#define kui_menu(ui, ...)     KUI__BLOCK(ui, KUI_LAYER, .variant = KUI_LAYER_MENU, __VA_ARGS__)
#define kui_menu_item(ui, label, ...) \
    kui_control_n((ui), KUI_MENU_ITEM, KUI_P(__VA_ARGS__), (label), kui__len(label))
/* A menu's line between groups of items. */
#define kui_menu_separator(ui)                                                 \
    kui_column((ui), .width = KUI_GROW, .pad = { .left = 10, .top = 4, .right = 10, \
                                                  .bottom = 4 })               \
        kui_separator(ui)
#define kui_menu_title(ui, label, ...) \
    kui_control_n((ui), KUI_MENU_TITLE, KUI_P(__VA_ARGS__), (label), kui__len(label))
#define kui_dropdown(ui, value, ...) \
    kui_control_n((ui), KUI_DROPDOWN, KUI_P(__VA_ARGS__), (value), kui__len(value))
#define kui_tab(ui, label, ...) \
    kui_control_n((ui), KUI_TAB, KUI_P(__VA_ARGS__), (label), kui__len(label))
/* A share bar (TK4c; Disks' partition map):
 *     kui_sharebar(ui, .value = chosen, .msg = MSG_PICK, .gap = 3,
 *                  .height = KUI_FIXED(64), .placeholder = "No partitions.")
 *         for (i = 0; i < n; i++)
 *             kui_share(ui, KUI_KEY_N("part", i), .share = sectors[i],
 *                       .checked = i == chosen, .color = KUI_ARGB(colour[i]))
 *                 kui_text(ui, names[i]);                                 */
#define kui_sharebar(ui, ...) KUI__BLOCK(ui, KUI_SHAREBAR, __VA_ARGS__)
#define kui_share(ui, ...)    KUI__BLOCK(ui, KUI_SHARE, __VA_ARGS__)
#define kui_nav(ui, label, ...) \
    kui_control_n((ui), KUI_NAV, KUI_P(__VA_ARGS__), (label), kui__len(label))
/* A dialog: a modal layer in the window's middle, its title at the top;
 * the program adds its content and, last, a row of buttons (the default
 * one rightmost). Close with kui_close. */
void kui_dialog_open(kui_ui *ui, const struct kui_props *p, const char *title);
/* The bars (DEFAULT_LOOK batches 3, 4): a menu bar (30 points), a tool bar
 * (a 48-point band, a dark line under it: kui_toolbar_line after it), a
 * status bar (28 points, a line above it), a tab view's page (the card a
 * KUI_TAB_PAGE tab joins). */
#define kui_menubar(ui, ...)                                                   \
    KUI__BLOCK(ui, KUI_ROW, .width = KUI_GROW, .height = KUI_SIZED(KUI_S_MENUBAR_HEIGHT), \
               .pad = { .left = 4, .right = 4, .top = 2, .bottom = 2 }, .gap = 2,     \
               .align_y = KUI_CENTER, __VA_ARGS__)
#define kui_toolbar(ui, ...)                                                   \
    KUI__BLOCK(ui, KUI_ROW, .width = KUI_GROW, .height = KUI_SIZED(KUI_S_TOOLBAR_HEIGHT), \
               .pad = KUI_EDGES_XY(12, 9), .gap = 4, .align_y = KUI_CENTER,     \
               .background = KUI_TOKEN(KUI_C_TOOLBAR), __VA_ARGS__)
#define kui_toolbar_line(ui)                                                   \
    kui_box((ui), .width = KUI_GROW, .height = KUI_FIXED(1),                    \
            .background = KUI_TOKEN(KUI_C_TOOLBAR_LINE))
#define kui_statusbar(ui, ...)                                                 \
    KUI__BLOCK(ui, KUI_ROW, .width = KUI_GROW, .height = KUI_SIZED(KUI_S_STATUSBAR_HEIGHT), \
               .pad = { .left = 10, .right = 10 }, .gap = 12, .align_y = KUI_CENTER,  \
               .background = KUI_TOKEN(KUI_C_TOOLBAR), __VA_ARGS__)
#define kui_tab_page(ui, ...)                                                  \
    KUI__BLOCK(ui, KUI_COLUMN, .width = KUI_GROW, .height = KUI_GROW, .radius = 6,  \
               .background = KUI_TOKEN(KUI_C_CARD), .pad = KUI_EDGES(12), __VA_ARGS__)
/* A card (look_card, DEFAULT_LOOK batch 3): a column on the card colour,
 * 8-point corners, the card's edge, 12 points in. Don't give it
 * .background, .border, .radius or .pad: they are the card's. */
#define kui_card(ui, ...)                                                      \
    KUI__BLOCK(ui, KUI_COLUMN, .background = KUI_TOKEN(KUI_C_CARD),             \
               .border = KUI_TOKEN(KUI_C_CARD_BORDER), .radius = 8,             \
               .pad = KUI_EDGES(12), __VA_ARGS__)
/* kui_group(ui, "Title", KUI_KEY("g")) { ...the card's content... } */
#define kui_group(ui, title, ...)                                              \
    for (int KUI__CAT(kui_once_, __LINE__) =                                    \
             (kui_group_open((ui), KUI_P(__VA_ARGS__), (title)), 0);            \
         !KUI__CAT(kui_once_, __LINE__);                                        \
         KUI__CAT(kui_once_, __LINE__) = 1, kui_group_close(ui))
/* kui_expander(ui, "Details", st->open, KUI_KEY("d"), .msg = M) { ... }:
 * the block runs only while open. */
#define kui_expander(ui, label, open, ...)                                     \
    for (int KUI__CAT(kui_ex_, __LINE__) =                                      \
             kui_expander_open((ui), KUI_P(__VA_ARGS__), (label), (open)) ? 1 : 2; \
         KUI__CAT(kui_ex_, __LINE__) < 3;                                       \
         KUI__CAT(kui_ex_, __LINE__) =                                          \
             (kui_expander_close((ui), KUI__CAT(kui_ex_, __LINE__) == 1), 3))   \
        if (KUI__CAT(kui_ex_, __LINE__) == 1)
/* Between two panes; between two table headers, it sizes the column before
 * it (rows line up when their cells have an 8-point gap, the splitter's). */
#define kui_splitter(ui, ...) kui_control_n((ui), KUI_SPLITTER, KUI_P(__VA_ARGS__), NULL, 0)
#define kui_time_picker(ui, ...) \
    kui_control_n((ui), KUI_SPINBOX, KUI_P(.variant = KUI_SPIN_TIME, __VA_ARGS__), NULL, 0)
#define kui_empty(ui, title, hint, ...) kui_empty_p((ui), KUI_P(__VA_ARGS__), (title), (hint))
#define kui_toast(ui, title, body, time, ...) \
    kui_toast_p((ui), KUI_P(__VA_ARGS__), (title), (body), (time))
/* A segmented control: a row holding kui_segment()s, on the decided track
 * (DEFAULT_LOOK batch 5). Don't give it .background, .border, .radius or
 * .pad: they are the track's. */
#define kui_segmented(ui, ...)                                                 \
    KUI__BLOCK(ui, KUI_ROW, .background = KUI_TOKEN(KUI_C_TRACK),               \
               .border = KUI_TOKEN(KUI_C_FIELD_BORDER), .radius = 8,            \
               .pad = KUI_EDGES(2), __VA_ARGS__)
/* A 1-point line across (or, _v, down) its parent (look_separator). */
#define kui_separator(ui) \
    kui_box((ui), .width = KUI_GROW, .height = KUI_FIXED(1), \
            .background = KUI_TOKEN(KUI_C_SEPARATOR))
#define kui_separator_v(ui) \
    kui_box((ui), .width = KUI_FIXED(1), .height = KUI_GROW, \
            .background = KUI_TOKEN(KUI_C_SEPARATOR))
static inline size_t kui__len(const char *s)
{
    size_t n = 0;
    while (s != NULL && s[n] != '\0')
        n++;
    return n;
}
/* The same with NUL-terminated text (NULL is ""). */
void kui_text_z(kui_ui *ui, const struct kui_props *p, const char *text);
void kui_button_z(kui_ui *ui, const struct kui_props *p, const char *label);

/* Style classes (TOOLKIT.md 6b): a named list of setters, defined once
 * and listed by elements (.classes = "big danger"). The setters are
 * copied. 0; -EINVAL (bad name: 1-31 bytes of letters, digits, '-' and
 * '_'; too many setters; a setter out of range); -EEXIST (the name is
 * taken); -E2BIG (KUI_MAX_CLASSES); -ENOMEM. */
int kui_class_add(kui_ui *ui, const char *name, const struct kui_setter *setters,
                  uint32_t count);
/* A template of the program's own, checked and copied (kui.h's limits;
 * parts of kinds ROW, COLUMN, STACK, GRID, TEXT, BOX, MARK only). Its id
 * goes in .template_id. 0; -EINVAL with the first problem; -E2BIG
 * (KUI_MAX_TEMPLATES); -ENOMEM. */
int kui_template_add(kui_ui *ui, const struct kui_template *t, uint32_t *id);
/* The built-in template of a control kind and variant (for a designer to
 * show, or to start a new one from); NULL if the kind has none. */
const struct kui_template *kui_template_builtin(enum kui_kind kind, uint8_t variant);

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
    KUI_EV_TEXT,                        /* typed characters: text, text_len
                                           (not the Space key: it comes as
                                           KUI_KEY_SPACE, which a text box
                                           types as ' ')                     */
    KUI_EV_MODIFIERS,                   /* Shift, Ctrl or Alt went down or up:
                                           modifiers (the menus' access keys
                                           are underlined while Alt is held)  */
};
enum kui_key {
    KUI_KEY_TAB = 1, KUI_KEY_ENTER, KUI_KEY_SPACE, KUI_KEY_ESCAPE,
    KUI_KEY_UP, KUI_KEY_DOWN, KUI_KEY_PAGE_UP, KUI_KEY_PAGE_DOWN,
    KUI_KEY_HOME, KUI_KEY_END, KUI_KEY_LEFT, KUI_KEY_RIGHT,
    KUI_KEY_BACKSPACE, KUI_KEY_DELETE,
    /* TK3c */
    KUI_KEY_F1, KUI_KEY_F2, KUI_KEY_F3, KUI_KEY_F4, KUI_KEY_F5, KUI_KEY_F6,
    KUI_KEY_F7, KUI_KEY_F8, KUI_KEY_F9, KUI_KEY_F10, KUI_KEY_F11, KUI_KEY_F12,
    KUI_KEY_ALT,                        /* Alt pressed and let go alone: the
                                           menu bar takes the keys (as F10)   */
    KUI_KEY_MENU,                       /* TK4c: the Menu (application) key   */
    KUI_KEY_INSERT,                     /* 1.1 (TK7): Insert (Task Manager's
                                           "add a startup app")               */
    KUI_KEY_BACK,                       /* 1.1 (TK7): the mouse's back side
                                           button (button 4), as a key: Files
                                           goes back, as Explorer does        */
    KUI_KEY_FORWARD,                    /* ... and its forward one (button 5) */
    /* a letter key (for Ctrl+A, C, X, V): its lowercase ASCII code, 'a'-'z';
     * 1.1: with Ctrl or Alt also a digit '0'-'9' and '=', '+', '-', ','
     * (Terminal's Ctrl+1..9 and Ctrl+=) */
};
#define KUI_MOD_SHIFT (1u << 0)
#define KUI_MOD_CTRL  (1u << 1)
#define KUI_MOD_ALT   (1u << 2)

struct kui_event {
    uint32_t size;                      /* sizeof(struct kui_event)           */
    uint32_t kind;                      /* enum kui_event_kind                */
    int32_t  x, y;                      /* pixels, in the window              */
    int32_t  delta;                     /* KUI_EV_WHEEL: lines, + down (1.1:
                                           with .button KUI_WHEEL_SIDEWAYS,
                                           + right)                          */
    const char *text;                   /* KUI_EV_TEXT: UTF-8, text_len bytes */
    uint32_t text_len;
    uint32_t button;
    uint32_t key;                       /* enum kui_key                       */
    uint32_t modifiers;
    uint64_t time_ms;                   /* when, monotonic ms (0: unknown, so
                                           no double-clicks are seen)        */
};

/* What kui_event did. */
#define KUI_HANDLED  (1u << 0)          /* the toolkit used the event         */
#define KUI_REDRAW   (1u << 1)          /* call kui_paint: damage was added   */
#define KUI_MESSAGE  (1u << 2)          /* messages are waiting (kui_message) */
#define KUI_REBUILD  (1u << 3)          /* a list scrolled: describe the frame
                                           again (other items are in sight)   */

/* Give the toolkit one input event (about the last frame ended). Returns
 * the KUI_HANDLED... bits; an unused event (a key no element took) is the
 * program's to handle. */
uint32_t kui_event(kui_ui *ui, const struct kui_event *e);

/* Time passes (TK3; kui_run calls it): the caret blinks while a text box
 * has the keys (for 10 seconds after the last input, then it stays),
 * spinners turn. `now_ms` is monotonic. Returns how many ms until it
 * wants to be called again (UINT32_MAX: not until the next input), and
 * adds damage for what changed (kui_damage). */
uint32_t kui_tick(kui_ui *ui, uint64_t now_ms);
/* What the last kui_tick did (TK3c): KUI_REDRAW (damage was added),
 * KUI_MESSAGE (a menu opened or closed under the resting pointer: take
 * the messages), KUI_REBUILD (a tooltip appears or goes: describe the
 * frame again; the toolkit adds the tooltip itself). */
uint32_t kui_tick_did(const kui_ui *ui);

/* The pointer's shape over the last frame (for the platform to show). */
enum kui_cursor {
    KUI_CURSOR_ARROW = 0,
    KUI_CURSOR_TEXT,                    /* over a text box's text             */
    KUI_CURSOR_RESIZE_LR,               /* a splitter between columns         */
    KUI_CURSOR_RESIZE_UD,               /* ... between rows                   */
    KUI_CURSOR_NONE,                    /* 1.2: no pointer (a film playing in
                                           full screen, the pointer still)   */
};
enum kui_cursor kui_cursor(const kui_ui *ui);

/* What a message is (kui_msg.what). */
#define KUI_WHAT_PRESS     0            /* pressed, toggled, set, edited, chosen */
#define KUI_WHAT_ACTIVATE  1            /* a list's item: Enter on it, or a
                                           double-click                      */
#define KUI_WHAT_EXPAND    2            /* a tree's item: Right (open it)     */
#define KUI_WHAT_COLLAPSE  3            /* ... Left (close it)                */
#define KUI_WHAT_CLOSE     4            /* a layer: Esc, or a click outside it */
/* A list with KUI_MULTI (several at once; TK3c). Its .value is the current
 * item (where the keys are; the focus ring is round it), each chosen
 * item's .checked is set, and the program keeps both. Its message says: */
#define KUI_WHAT_TOGGLE    5            /* Ctrl+click or Space: item .value in
                                           or out of the choice              */
#define KUI_WHAT_RANGE     6            /* Shift+click, Shift+keys: choose
                                           exactly .value to .last (either
                                           order; .value is where it started) */
#define KUI_WHAT_RANGE_ADD 7            /* Ctrl+Shift+click: add .value to .last */
#define KUI_WHAT_ALL       8            /* Ctrl+A: choose every item          */
#define KUI_WHAT_CURRENT   9            /* Ctrl+keys: the current item moves to
                                           .value, the choice stays          */
/* TK4: keys no element used, for an app that asked (kui_app_def's
 * keys_msg): .value the key (KUI_KEY_... or 'a'-'z'), .last its
 * modifiers; or typed text in .text. */
#define KUI_WHAT_KEY      10
#define KUI_WHAT_TEXT     11
/* TK4: a KUI_TRACK custom element's pointer, .x and .y in the element (a
 * drag's may be outside it): */
#define KUI_WHAT_HOVER    12            /* the pointer moved over it          */
#define KUI_WHAT_LEAVE    13            /* ... and left it                    */
#define KUI_WHAT_DOWN     14            /* the button went down on it; .last:
                                           1, or 2 for a double-click        */
#define KUI_WHAT_DRAG     15            /* moved with the button held         */
#define KUI_WHAT_UP       16            /* let go; .value 1 if over it (a click
                                           when it didn't move), 0 elsewhere
                                           or when the window lost the keys  */
#define KUI_WHAT_WHEEL    17            /* the wheel over it: .value lines (+
                                           down); 1.1: .last KUI_WHEEL_SIDEWAYS
                                           for a sideways wheel (+ right), and
                                           .modifiers the wheel's own (Ctrl:
                                           zoom, Shift: sideways)            */
/* TK4c: the person asked for a menu of what this is about (a right-click,
 * the Menu key, Shift+F10). Sent by a list's item (the list's message,
 * .value the item's index), a share (its bar's, .value its place) and a
 * KUI_TRACK custom element (its own, .value 0); by keys, by the focused
 * list or share bar about its chosen one (.value, -1 none). .x and .y are
 * in the WINDOW (where to put the menu: KUI_PLACE_AT): the pointer, or
 * for keys the chosen one's bottom left (else the element's). */
#define KUI_WHAT_MENU     18
/* TK5a: the system file chooser's answers (kui_choose), source PROGRAM:
 * CHOSEN .value the open handle (>= 0, the app's to close) or a negative
 * status (-ECANCELED: the person said no), .text the path (text_len
 * bytes, valid during update), .last the request kui_choose returned,
 * .x the mode (WM_CHOOSE_*). SAVED: .value 0 or why the save failed,
 * .last the request. */
#define KUI_WHAT_CHOSEN   19
#define KUI_WHAT_SAVED    20
/* TK8a: a task's work returned (kui_task_start), source PROGRAM - or
 * AGENT with its .agent when update started it for an agent's message:
 * .value what the work returned (>= 0 a result, < 0 an error, -ECANCELED when it
 * stopped because it was asked to), .last the task's id. */
#define KUI_WHAT_TASK     21
/* 1.1 (TK7), source PROGRAM unless said: a watched handle is ready
 * (kui_watch): .value the handle, .last what it is (HANDLE_READABLE,
 * HANDLE_HUNG_UP: src/abi/syscall.h; HANDLE_INVALID if it was closed
 * while watched, and the watch ends). A tray icon was clicked (kui_tray_set): .value its id, .x the
 * button (1 left, 2 right, 3 middle), source PERSON. Its menu's item was
 * chosen (kui_tray_menu): .value the icon's id, .last the item's index,
 * source PERSON. The person summoned the program (kui_app_def.summon_msg),
 * source PERSON. */
#define KUI_WHAT_READY     22
#define KUI_WHAT_TRAY      23
#define KUI_WHAT_TRAY_MENU 24
#define KUI_WHAT_SUMMON    25
/* 1.1 (TK7): a KUI_RAW_KEYS element's key event: kui_msg.raw and
 * .raw_size, valid only during that update (kui_app_raw_key) */
#define KUI_WHAT_RAW_KEY   26
/* 1.1 (TK7): the middle button pressed on an element with a .msg that
 * takes clicks (a control, a KUI_TRACK custom element): .value its
 * .value. A browser's or a terminal's tab closes so. */
#define KUI_WHAT_MIDDLE    27
/* 1.1 (TK7): a KUI_TELL_SIZE custom element was laid out at a new size (or
 * for the first time): .value its width, .last its height, in pixels.
 * Terminal fits its grid, a canvas its picture. Sent from kui_end, source
 * PROGRAM; kui_app_frame takes it at once and describes the frame again,
 * so the first picture drawn already has the new size. */
#define KUI_WHAT_SIZE      28
/* 1.1 (TK7): the person minimized the main window (kui_app_def's
 * minimize_msg; source PERSON): Search goes into the tray then. */
#define KUI_WHAT_MINIMIZE  29
/* 1.1 (TK7; Kovalen only): files dragged from another window (or the
 * desktop) over the main window, for an app that asked (kui_accept_drops),
 * source PERSON: .value the drag's id, .last the phase (KUI_DROP_...),
 * .x .y the pointer in the window (pixels), .modifiers the keys held, and
 * .raw the desktop's struct wm_drag_info (wm/wm.h: the paths, the actions
 * the source allows, a drop's action), valid during the update only. To
 * ENTER and OVER the app answers with kui_drag_answer (what a drop there
 * would do, or 0: no) and shows where it would go; LEAVE: stop showing it;
 * DROP: do it. DONE ends a drag the app started (kui_drag_start): .x is
 * the result, WM_DRAG_DROPPED or WM_DRAG_CANCELLED. */
#define KUI_WHAT_DROP      30
enum kui_drop_phase {
    KUI_DROP_ENTER = 1, KUI_DROP_OVER, KUI_DROP_LEAVE, KUI_DROP_DROP, KUI_DROP_DONE,
};
/* 1.2: a frame is coming (kui_frames): source PROGRAM, .value the
 * monotonic nanoseconds at which the frame drawn now reaches the screen. */
#define KUI_WHAT_FRAME     31
/* 1.8: an on-screen keyboard's window (kui_keyboard_window) was told
 * where its keys go: .raw is the platform's record (Kovalen: struct
 * wm_keys_info, wm/wm.h), .value its reason (0: keys go to a window). */
#define KUI_WHAT_KEY_TARGET 32
/* 1.9: the Magnifier's lens (kui_magnifier) as the platform shows it:
 * .raw is its record (Kovalen: struct wm_magnifier_info, wm/wm.h),
 * .value its reason (0: as asked). */
#define KUI_WHAT_MAGNIFIER  33
/* 1.9: a snip the person took, or why none (kui_snipper): .raw is its
 * record (Kovalen: struct wm_snip_info, wm/wm.h; its pixels valid only
 * during update - copy them), .value its result (0: taken). .raw NULL
 * with a negative .value: the ask couldn't be sent at all (that error;
 * audit 17) - no answer will come for it. */
#define KUI_WHAT_SNIP       34
/* 1.14: the person pressed a control of the app's media session on the
 * desktop's media island, or a media key (kui_media_listener): .raw is
 * the platform's record (Kovalen: struct wm_media_event, wm/wm.h), .value
 * its `what` (WM_MEDIA_EV_*), source PERSON - or PROGRAM for a refusal. */
#define KUI_WHAT_MEDIA      35
/* 1.15: the program is asked to end from outside - the system's shut
 * down or restart, the person's End task (kui_on_terminate). Source
 * PROGRAM; the app ends when update returns. */
#define KUI_WHAT_TERMINATE  36
/* (KUI_WHAT_PRESS on such a list: choose only .value, which is current.) */

/* What a text control's message says (kui_msg.value). */
#define KUI_EDIT_CHANGED  0             /* .text is the new text              */
#define KUI_EDIT_SUBMIT   1             /* Enter in a one-line box (.text too) */
#define KUI_TEXT_MAX      (256u * 1024u)

/* The clipboard, which the platform provides (kui_run does in TK3; a test
 * gives its own): get copies at most `size` bytes of the clipboard's text
 * into `buffer` and returns how many, or a negative error; put replaces
 * it, returning 0 or a negative error. */
struct kui_clipboard {
    uint32_t size;                      /* sizeof(struct kui_clipboard)       */
    long   (*get)(void *user, char *buffer, size_t size);
    int    (*put)(void *user, const char *text, size_t length);
    void    *user;
};
void kui_set_clipboard(kui_ui *ui, const struct kui_clipboard *clipboard);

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
    int64_t  value;                     /* check box, switch: the new state
                                           (1 on, 0 off); radio: 1; a text:
                                           KUI_EDIT_...; spin box: the value  */
    uint32_t what;                      /* KUI_WHAT_...                        */
    const char *text;                   /* a text control: its text when the
                                           message is taken (not NUL-ended:
                                           text_len); valid until the next
                                           event or kui_end: copy it          */
    uint32_t text_len;
    int32_t  x, y;                      /* custom elements: pointer, in the
                                           element; KUI_WHAT_MENU: in the
                                           window; else 0                     */
    int64_t  last;                      /* KUI_WHAT_RANGE...: the range's end  */
    /* 1.1 (TK7) */
    const void *raw;                    /* KUI_WHAT_RAW_KEY: the platform's
                                           event, during the update only     */
    uint32_t raw_size;
    uint32_t modifiers;                 /* KUI_MOD_... when the button went
                                           down: a KUI_TRACK element's
                                           messages and KUI_WHAT_MIDDLE; the
                                           key's, for a text control's
                                           message sent by a key (Ctrl+Enter) */
    uint32_t window;                    /* the window whose element sent it
                                           (kui_window_open's number; 0 the
                                           main window, and every message
                                           not from an element)              */
    /* 1.3 */
    uint32_t button;                    /* a KUI_TRACK element's DOWN, DRAG
                                           and UP: the button held (1 left,
                                           2 middle, 3 right: KUI_ALL_BUTTONS);
                                           0 for every other message         */
};
/* Take the oldest waiting message: true and *out filled, or false. */
bool kui_message(kui_ui *ui, struct kui_msg *out);
/* Messages refused because the queue was full (should stay 0). */
uint64_t kui_messages_lost(const kui_ui *ui);

/* ------------------------- 1.4: a scroll bar for a custom element -- */
/*
 * A custom element that scrolls itself - what is in sight is the
 * program's to decide: Terminal's text and its history, Paint's canvas -
 * can't be a KUI_SCROLL container, so kui can't draw its bar. These give
 * it kui's own bar instead of one of its own (TOOLKIT.md "Built in 1.4"):
 * at rest exactly the bar kui's scroll containers draw, and the owner's
 * decided look for the pointer near it, on the thumb and dragging
 * (DEFAULT_LOOK.md batch 2, B). The program keeps a struct kui_scrollbar
 * in its state - where the bar is and its numbers - and:
 *
 *     // its painter (pixels as the painter's surface has them)
 *     kui_scrollbar_paint(s, &st->bar, r.x, r.y, theme, scale);
 *     // its update, for each KUI_TRACK message of the element
 *     uint32_t did = kui_scrollbar_pointer(&st->bar, m, m->x, m->y, scale);
 *     if (did & KUI_SCROLLBAR_MOVED)  scroll to st->bar.position;
 *     if (did & KUI_SCROLLBAR_USED)   the message was the bar's: done;
 *     if (did & KUI_SCROLLBAR_REDRAW) change the painter's version;
 *
 * The bar's room (`rect`) is the program's: KUI_SCROLLBAR_ROOM points
 * across is what kui's bars and look's took. A click on the track moves
 * a `page`; the thumb is dragged; the wheel and the keys stay the
 * program's (they scroll its content, not the bar). Any numbers are taken
 * - a total below zero, more in sight than there is, a position past the
 * end, values near 2^63 - and kept to what makes sense; nothing is drawn
 * outside `rect` moved by dx, dy, nor outside the surface's clip.
 *
 * Not an element: no agent action reaches it, and the meaning tree shows
 * the custom element as it always did; the program offers its own way to
 * scroll to people and agents (its keys, its commands).
 */
#define KUI_SCROLLBAR_ROOM 12           /* points: a bar's room across        */
enum kui_scrollbar_part {
    KUI_SCROLLBAR_NONE = 0,
    KUI_SCROLLBAR_BACK,                 /* the track before the thumb         */
    KUI_SCROLLBAR_FORWARD,              /* ... after it                       */
    KUI_SCROLLBAR_THUMB,
};
struct kui_scrollbar {
    uint32_t        size;               /* sizeof(struct kui_scrollbar)       */
    struct gfx_rect rect;               /* pixels, in the element's messages'
                                           coordinates; empty: no bar         */
    bool            across;             /* false: up and down, along the right
                                           edge; true: across, along the
                                           bottom                             */
    int64_t         total;              /* the content's length, any unit     */
    int64_t         visible;            /* how much of it is in sight         */
    int64_t         position;           /* the first unit in sight            */
    int64_t         page;               /* a click on the track moves this
                                           far (0: `visible`)                 */
    /* kept by kui_scrollbar_pointer, read by kui_scrollbar_paint; zero to
     * start */
    uint8_t         hot;                /* enum kui_scrollbar_part under the
                                           pointer                            */
    bool            dragging;           /* the thumb is held                  */
    int32_t         grab;               /* ... this far from its start, pixels */
};
/* What kui_scrollbar_pointer did. */
#define KUI_SCROLLBAR_USED   (1u << 0)  /* the message was the bar's          */
#define KUI_SCROLLBAR_MOVED  (1u << 1)  /* .position changed                  */
#define KUI_SCROLLBAR_REDRAW (1u << 2)  /* how it looks changed               */
/* The thumb's box, the bar's whole thickness (empty when everything is in
 * sight, or for a bar that isn't one: a wrong size, an empty rect). */
struct gfx_rect kui_scrollbar_thumb(const struct kui_scrollbar *sb, uint32_t scale);
/* The part of the bar at x, y (NONE outside it, or with nothing to scroll). */
enum kui_scrollbar_part kui_scrollbar_hit(const struct kui_scrollbar *sb, int32_t x, int32_t y,
                                          uint32_t scale);
/* The position that puts the thumb's start at pixel `at` along the bar,
 * 0 to total - visible. */
int64_t kui_scrollbar_position_at(const struct kui_scrollbar *sb, int32_t at, uint32_t scale);
/* Draw the bar at its rect moved by dx, dy, in `theme` (NULL: the
 * built-in dark one) at `scale`; over what the program drew under it. */
void kui_scrollbar_paint(struct gfx_surface *s, const struct kui_scrollbar *sb, int32_t dx,
                         int32_t dy, const struct kui_theme *theme, uint32_t scale);
/* A KUI_TRACK message of the element (HOVER, LEAVE, DOWN, DRAG, UP; the
 * left button only), the pointer at x, y in the rect's coordinates (for
 * most programs m->x, m->y): the KUI_SCROLLBAR_... bits. Other messages
 * do nothing (0). */
uint32_t kui_scrollbar_pointer(struct kui_scrollbar *sb, const struct kui_msg *m, int32_t x,
                               int32_t y, uint32_t scale);

/* --------------------------------------------- meaning (people and AI) -- */

/* What can be done to an element without a pointer: by the keyboard's
 * owner, an accessibility tool or an agent (C2). */
enum kui_action {
    KUI_ACT_PRESS = 1,                  /* a button or focusable custom       */
    KUI_ACT_FOCUS,                      /* give it the keyboard               */
    KUI_ACT_MENU,                       /* TK4c: ask for its menu, as the Menu
                                           key would (KUI_WHAT_MENU): a list's
                                           item, a share, a tracking custom
                                           element, a list or share bar      */
    /* (a check box, switch or radio's press is its toggle) */
};
/* Do `action` to the element `id` of the last frame, as `source` (and
 * `agent`). 0; -ENOENT no such element; -EPERM disabled; -ENOSYS the
 * element has no such action; -ENOSPC the message queue is full; as an
 * agent also -EAGAIN and -EACCES (AGENTS IN A WINDOW). */
int kui_act(kui_ui *ui, kui_id id, enum kui_action action, enum kui_source source,
            uint32_t agent);

/* Set a slider (the one action with a value): as if the person moved it
 * to `value` (clamped to its range and step). Also a splitter's size, a
 * list's item, a calendar's date and a share bar's share (its place;
 * -ERANGE past its shares). K566 (kui 1.7): and a spin box's value, as if
 * typed and Enter pressed - clamped to .min-.max (a time picker's without
 * a range: 00:00-23:59, minutes) but, as typed text, not moved onto
 * .step; -ENOMEM when its edit state can't be made. 0; -ENOENT; -EPERM disabled; -ENOSYS not one
 * of those with a .msg; -ERANGE beyond 32 bits; -ENOSPC the queue is
 * full. */
int kui_act_value(kui_ui *ui, kui_id id, int64_t value, enum kui_source source,
                  uint32_t agent);

/* Choose in a list as a person would with clicks and keys: `what` is a
 * KUI_WHAT_ (PRESS, ACTIVATE; on a KUI_MULTI list also TOGGLE, RANGE,
 * RANGE_ADD, ALL, CURRENT), `value` and `last` items (last only for
 * ranges). 0; -ENOENT; -EPERM disabled; -ENOSYS not a list with a .msg,
 * or a several-at-once `what` on a list without KUI_MULTI; -ERANGE an
 * item past .count; -ENOSPC the queue is full. */
int kui_act_choose(kui_ui *ui, kui_id list, uint32_t what, int64_t value, int64_t last,
                   enum kui_source source, uint32_t agent);

/* Type into a text box or text area as if a person had (replacing its
 * text with `text`, `length` bytes of UTF-8): it sends the change message
 * with the source. 0; -ENOENT; -EPERM disabled, or a password box (agents
 * never type passwords: TOOLKIT.md section 9); -ENOSYS not a text box;
 * -E2BIG longer than its .max_length; -EINVAL not UTF-8, or control
 * characters (a text area takes '\n'); -ENOSPC the queue is full. */
int kui_act_text(kui_ui *ui, kui_id id, const char *text, size_t length,
                 enum kui_source source, uint32_t agent);

/* AGENTS IN A WINDOW (TK8a; docs/AI.md 3.1: the person can see, limit,
 * pause and stop what an agent does, without the agent's help). Every
 * kui_act* call as KUI_SOURCE_AGENT goes through these rules first:
 *   - the window's agent switch: on (the default), paused (refused with
 *     -EAGAIN: try again later) or off (-EACCES);
 *   - KUI_PERSON_ONLY on the element or a container around it (-EACCES);
 *   - (1.1) only what the person could reach now (-EACCES): nothing
 *     behind an open dialog, nothing in the window behind an open menu,
 *     drop-down or flyout - the pop-ups on top (above the highest dialog)
 *     only, as the pointer and the keys reach them;
 *   - then the rules every source has (disabled, no such action, ...).
 * Before all of them (K539): in a program that runs as root, every agent
 * action is refused (-EACCES, "agents never act in a window of a program
 * running as root") - whatever the switch says, which can't lower it.
 * A program, the desktop or a self-test sets the switch; agents can't.
 * kui_refusal says which rule refused the last kui_act* call, in words an
 * agent can pass on to the person. */
enum kui_agents {
    KUI_AGENTS_ON = 0,
    KUI_AGENTS_PAUSED,
    KUI_AGENTS_OFF,
};
/* 0, or -EINVAL. */
int  kui_set_agents(kui_ui *ui, enum kui_agents mode);
enum kui_agents kui_agents(const kui_ui *ui);
/* Why the last kui_act* call on this ui was refused ("agents are paused
 * in this window", "the element is for the person only", "the element is
 * disabled", ...), or "" when it was done. A constant string: never NULL,
 * never freed. */
const char *kui_refusal(const kui_ui *ui);

/* Every agent's action, done or refused, as it happens (on the UI
 * thread, inside the kui_act* call): for a window's "an agent is acting"
 * mark, for the person's view of what agents did, and for the action
 * records (docs/AGENTS.md). The text an agent typed is not passed, only
 * its length. */
enum kui_agent_act_kind {
    KUI_AGENT_ACT = 1,                  /* kui_act: .action                    */
    KUI_AGENT_ACT_VALUE,                /* kui_act_value: .value               */
    KUI_AGENT_ACT_CHOOSE,               /* kui_act_choose: .action the what,
                                           .value and .last                    */
    KUI_AGENT_ACT_TEXT,                 /* kui_act_text: .value the length     */
};
struct kui_agent_act {
    uint32_t size;                      /* sizeof(struct kui_agent_act)       */
    uint32_t kind;                      /* enum kui_agent_act_kind            */
    uint32_t agent;
    kui_id   element;
    uint32_t action;
    int64_t  value, last;
    int      result;                    /* 0 done, or the refusal's error     */
    const char *refusal;                /* kui_refusal's words ("" if done)   */
};
typedef void (*kui_agent_watch_fn)(void *user, const struct kui_agent_act *act);
/* NULL stops watching. */
void kui_set_agent_watch(kui_ui *ui, kui_agent_watch_fn watch, void *user);

/* The meaning tree of the last frame as versioned text (C1; "kui-meaning
 * 1"): one line per element - role, id, name, state, actions, rectangle -
 * indented by depth. Format in docs/TOOLKIT.md section 6. Writes at most
 * `size` bytes, NUL-terminated if size > 0; returns the length it needs
 * (without the NUL), like snprintf. */
size_t kui_meaning(const kui_ui *ui, char *buffer, size_t size);

/* ------------------------------------------------------ looking back -- */

/* THE INSPECTOR (TK8c; TOOLKIT.md section 6c): a developer's view of one
 * element of the last frame, like a web browser's developer tools. Off
 * unless the program (or the platform, for the person) turns it on:
 * kui_set_inspect. No kui_act* call can turn it on. kui_inspect gives a
 * versioned text, one fact a line:
 *
 *     kui-inspect 1
 *     element button
 *     id 3f2a...
 *     rect 12 8 96 32
 *     focused no
 *     classes danger
 *     text = Delete
 *     variant = danger
 *     ...                  (every property the catalogue gives the element,
 *                           as a layout file writes it)
 *     msg 5
 *
 * A text property is left out when empty; key, template and anchor are
 * not kept by a frame. A password box's text is "(hidden)". 0 and *out
 * (malloc'd, NUL-ended; free it), -EACCES (off), -ENOENT (no such
 * element), -ENOMEM. */
void kui_set_inspect(kui_ui *ui, bool on);
bool kui_inspect_allowed(const kui_ui *ui);
int  kui_inspect(const kui_ui *ui, kui_id id, char **out, size_t *length);
/* The id an element with `key` under `parent` has (0 parent: the root). */
kui_id kui_child_id(kui_id parent, uint64_t key);
/* The rectangle (pixels) of element `id` in the last frame; false if none. */
bool kui_rect_of(const kui_ui *ui, kui_id id, struct gfx_rect *out);
/* 1.1 (TK7): scroll the scroll areas around element `id` of the last
 * frame so it is in sight (a search result's setting; nothing moves if it
 * already is). The keyboard stays where it was. 0, or -ENOENT. */
int kui_reveal(kui_ui *ui, kui_id id);
/* 1.1 (TK7): put the selection of text control `id` (a field, a text
 * area, a password or spin box) from byte `anchor` to `caret` (either
 * way round), kept to its text (SIZE_MAX: its end) and to whole letters
 * (a range grows to the letters it touches; a bare caret inside a letter
 * goes back to its start). Typing then replaces it; the keyboard stays
 * where it was. Done now when the last frame has the control and its
 * text is in; else at the next kui_end that describes it (a rename box
 * just opened: Files chooses the name and not its extension, as
 * Windows does) - only one is kept, and an id the next frame lacks
 * chooses nothing. 0, -EINVAL (no ui or id 0), -ENOSYS (the last
 * frame's element of that id is no text control), -ENOMEM. */
int kui_text_select(kui_ui *ui, kui_id id, size_t anchor, size_t caret);
/* The element with the keyboard, or 0. */
kui_id kui_focused(const kui_ui *ui);
/* 1.1 (TK7): a sideways wheel (kui_event .button with KUI_EV_WHEEL, and
 * KUI_WHAT_WHEEL's .last): .delta lines, + right. kui's own boxes scroll
 * up and down only and leave it; a KUI_TRACK element gets it only with
 * KUI_SIDEWAYS_WHEEL. Not a mouse
 * button's number: in 1.0 a wheel's .button meant nothing, and programs
 * that put 1 there (a left button) keep an up-and-down wheel. */
#define KUI_WHEEL_SIDEWAYS 0x100u
/* 1.1 (TK7): give element `id` the keyboard - now if the last frame has
 * it, else at the end of the next frame that does (a path box that a key
 * just asked for, described from the next view on). Only one is kept: a
 * later call replaces it. Not into or out of a pop-up above it (a menu or
 * a box has the keyboard until it closes); an element that can't take
 * the keyboard is passed over. 0, or -EINVAL (no ui or id 0). */
int kui_focus_soon(kui_ui *ui, kui_id id);
/* 1.1 (TK7): scroll list `list` so its item `index` is in sight, at the
 * end of the next frame described (the items a program just gave it - a
 * folder read again, its selection kept - are in that frame, not in the
 * last one; the keys and kui_act_value already bring an item into sight
 * themselves). Only one is kept: a later call replaces it. kui_app_frame
 * describes the frame once more when it scrolled, so the items that came
 * into sight are drawn at once. An index past the list's count then is
 * dropped. 0, or -EINVAL (no ui or list 0). */
int kui_list_reveal(kui_ui *ui, kui_id list, uint32_t index);
/* Elements in the last frame. */
uint32_t kui_element_count(const kui_ui *ui);
/* The frame's size in points (TK4): for a view whose layout depends on
 * the window's size (a panel shown only when it is wide). The size given
 * to kui_begin, divided by the scale. */
void kui_frame_points(const kui_ui *ui, int32_t *width, int32_t *height);

/* --------------------------------------------- the declarative app -- */
/*
 * TK3 (TOOLKIT.md section 5): an app is its state, a view that describes
 * the window for that state, and an update that changes the state for
 * each message. The toolkit calls view again after every update (and
 * redraws only what changed), so the app never keeps pointers to
 * controls.
 *
 *     static void view(kui_ui *ui, const void *state, void *user);
 *     static void update(kui_app *app, void *state, const struct kui_msg *m,
 *                        void *user);
 *     int main(void) { struct counter s = {0};
 *                      return kui_run("Counter", &s, sizeof s, view, update); }
 *
 * Messages come from the window's elements (kui_msg: who acted, C2), from
 * timers (source PROGRAM, value the timer's id) and from kui_post (other
 * threads, or the app's own later work; source PROGRAM).
 *
 * UNDO (C3, docs/AI.md "undo and recovery"): an update that changed the
 * state in a way a person may want back calls kui_undoable(app). The
 * toolkit keeps the state as it was before that message (the state must
 * then be plain data of state_size bytes - no pointers to memory it owns)
 * and Ctrl+Z / Ctrl+Y (or Ctrl+Shift+Z) take it back and forth, as do
 * kui_undo and kui_redo. Typing into one text box is one undo step until
 * another element changes. Each step remembers who acted, so an agent's
 * changes can be shown and taken back (kui_undo_peek).
 *
 * kui_run opens a window on Kovalen and runs until kui_quit or the
 * window is closed. The same app runs without a screen through
 * kui_app_create, kui_app_frame, kui_app_event and kui_app_tick (tests,
 * an app's --selftest).
 */
typedef struct kui_app kui_app;
typedef void (*kui_view_fn)(kui_ui *ui, const void *state, void *user);
typedef void (*kui_update_fn)(kui_app *app, void *state, const struct kui_msg *m, void *user);

struct kui_app_def {
    uint32_t      size;                 /* sizeof(struct kui_app_def)         */
    const char   *title;                /* the window's (copied by kui_run)   */
    const char   *icon;                 /* a picture in /res for the taskbar  */
    int32_t       width, height;        /* the window's first size, points
                                           (0: 640 x 400)                     */
    bool          resizable;
    void         *state;                /* the app's own                       */
    size_t        state_size;           /* bytes, for undo (0: no undo)       */
    kui_view_fn   view;
    kui_update_fn update;
    void         *user;                 /* given back to view and update      */
    uint32_t      close_msg;            /* the window's X sends this (the app
                                           decides: kui_quit); 0: it quits    */
    const struct kui_theme *theme;      /* NULL: the built-in dark theme      */
    uint32_t      scale;                /* percent; 0: 100                    */
    uint32_t      max_elements;         /* kui_config's; 0: the default       */
    uint32_t      text_bytes;
    uint32_t      keys_msg;             /* TK4: keys and typing no element used
                                           come to update as this message
                                           (KUI_WHAT_KEY, KUI_WHAT_TEXT; 1.1:
                                           .window says which window); 0:
                                           they are dropped                 */
    /* TK4: called once before the first frame, to add the app's style
     * classes and templates (kui_app_ui), install layout files and start
     * its timers; a negative return stops the app (kui_app_create returns
     * it) */
    int         (*setup)(struct kui_app *app, void *user);
    /* K481: when the person's choices change (kui_app_follow), update
     * gets this message (source PROGRAM), to re-read kui_get_choices;
     * 0: none (the view is described again all the same) */
    uint32_t      choices_msg;
    /* K486: when the window is really in front of the person - its first
     * frame composed by the desktop, not minimized, and the active window
     * - update gets this message (source PROGRAM) with value 1; when it
     * stops being any of these, value 0. For a dialog that must not take
     * a click or a key meant for something else before the person can
     * see it (portalk's agent question and root dialog start their
     * arming delay from here). 0: none. kui_run only: headless, nothing
     * sends it. */
    uint32_t      shown_msg;
    /* 1.1 (TK7): the person asked the desktop for this program (its
     * system-wide key, Search's Ctrl+Space): update gets this message
     * (source PERSON, what KUI_WHAT_SUMMON) - typically to show its
     * window and kui_bring_to_front. 0: none (the window is brought to
     * the front by kui_run itself). */
    uint32_t      summon_msg;
    /* 1.1 (TK7): the person minimized the main window: update gets this
     * message (source PERSON, what KUI_WHAT_MINIMIZE), and may hide the
     * window (kui_app_show) to live in the tray. 0: none. kui_run only. */
    uint32_t      minimize_msg;
};

/* Run an app in a window (Kovalen only): its exit code - kui_quit's, 0 if
 * the window was closed - or a negative error before it could start. */
int kui_run(const char *title, void *state, size_t state_size, kui_view_fn view,
            kui_update_fn update);
int kui_run_app(const struct kui_app_def *def);
/* The system's theme for dark or light (Kovalen only, with kui_run): the
 * dark one compiled in, the light one read from /res/themes/light.theme
 * once (the dark one, said once, if that file is broken). What kui_run
 * passes to kui_app_follow; self-tests use it to draw an app the way a
 * person who chose light sees it. Never NULL. */
const struct kui_theme *kui_system_theme(bool dark);
/* The system file chooser (TK5a; Kovalen only, inside kui_run). The
 * person chooses in the system's window (it has the system mark) and the
 * answer comes to update as `msg` with KUI_WHAT_CHOSEN; the app gets the
 * file opened, and never the right to look around for itself. `mode`
 * WM_CHOOSE_OPEN, _SAVE or _FOLDER (wm/protocol.h); `start` a folder, or
 * with Save the file's old path (NULL or "": where this program last
 * chose); `name` Save's suggested name; `types` "txt md" (NULL: any).
 * Returns the request (> 0), or -EINVAL, -EBUSY (two open already),
 * -ENOSYS (no desktop: nothing to ask with), -ENAMETOOLONG.
 *
 * Save hands over an empty temporary file to write (WRITE only); the
 * chosen file changes only when the app says so - after closing that
 * handle (while it is open the commit fails with -EBUSY): kui_save_finish(app,
 * request, true) puts it in place (synced; the old one kept whole until
 * then), false throws it away. Its result comes as `msg` again with
 * KUI_WHAT_SAVED. An app that quits mid-save leaves the old file. */
int kui_choose(kui_app *app, uint32_t msg, unsigned mode, const char *start, const char *name,
               const char *types);
int kui_save_finish(kui_app *app, uint32_t request, bool commit);
/* The system's root dialog (1.1, TK7; Kovalen only, inside kui_run;
 * wm/protocol.h "ROOT WORK"): one of the system's root jobs - `action`
 * WM_ROOT_INSTALL_APP (`argument` the .kapp's absolute path),
 * WM_ROOT_UNINSTALL_APP, _CREATE_ACCOUNT or _DELETE_ACCOUNT (`argument`
 * the name; `option`: its data or home too), or (K539) WM_ROOT_RUN_PROGRAM
 * (`argument` the command line, its program a full /bin path; started
 * detached, so 0 means started). The person types root's
 * password in the system's window - never in the app. The answer comes
 * to update as `msg` with KUI_WHAT_CHOSEN, .x WM_CHOOSE_ROOT, .last the
 * request and .value the status only: 0 done, -ECANCELED the person said
 * no, -EIO the job failed (the dialog said why), or the desktop's error.
 * Returns the request (> 0), or -EINVAL, -ENOENT (the main window is
 * hidden), -EBUSY (two requests open), -ENOSYS (no desktop). */
int kui_ask_root(kui_app *app, uint32_t msg, unsigned action, const char *argument, bool option);
/* Drag and drop between windows (1.1, TK7; Kovalen only, inside kui_run;
 * wm/wm.h "DRAG AND DROP"). kui_accept_drops: files dragged over the main
 * window come to update as `msg` with KUI_WHAT_DROP (0 stops it; without
 * it every drag is refused). It may be called before kui_run (in setup).
 * kui_drag_start: start dragging `paths` (absolute, `count` of them) out
 * of the main window, allowing `actions` (WM_DRAG_COPY, WM_DRAG_MOVE) -
 * from a list's KUI_WHAT_DRAG; the desktop has the pointer until the
 * drag's DONE comes, and the drag's id goes to *id. kui_drag_answer: the
 * answer to an ENTER or OVER (`action` WM_DRAG_COPY, WM_DRAG_MOVE or 0).
 * Each returns 0, or -EINVAL, -ENOENT (no main window), -ENOSYS (no
 * desktop, or not inside kui_run: a self-test), or the desktop's error
 * (wm_drag_start's -EBUSY, -E2BIG...). None is an element: no agent
 * action reaches them. */
int kui_accept_drops(kui_app *app, uint32_t msg);
int kui_drag_start(kui_app *app, const char *const *paths, size_t count, uint32_t actions,
                   uint32_t *id);
int kui_drag_answer(kui_app *app, uint32_t id, uint32_t action);

/*
 * ASKING THE WINDOW (1.1, TK7; TOOLKIT.md 6d). Calls on the UI thread
 * that ask something of the app's window or the desktop; kui_run carries
 * them out on its next turn. Without a window (a self-test, kui_app_create
 * alone) they are kept and can be read back (kui_app_title,
 * kui_app_watching, kui_app_tray), so the same code is tested headless.
 * None of them is an element: no agent action can reach them, only the
 * program's own code.
 */
#define KUI_TITLE_MAX 64                /* bytes with the NUL (the desktop's) */
/* The title bar's text while the app runs (Music's song, Notepad's file):
 * 0, -EINVAL (NULL, not UTF-8, or a control character), -ENAMETOOLONG
 * (KUI_TITLE_MAX bytes or more), -ENOMEM. */
int kui_set_title(kui_app *app, const char *title);
/* The title now ("" if none was given); valid until the next kui_set_title. */
const char *kui_app_title(const kui_app *app);
/* Bring the window to the front and make it the active one (a summoned
 * Search). The desktop decides; 0, or -EINVAL. */
int kui_bring_to_front(kui_app *app);
/* Watch one of the program's own handles (a pipe, a port: Terminal's
 * shell): when it is readable or hung up, update gets `msg` once, with
 * KUI_WHAT_READY. Call it again to wait again (after reading), so a
 * handle that stays readable never keeps the loop spinning. Watching a
 * handle already watched changes its message. 0, -EINVAL (handle < 0,
 * msg 0), -ENOSPC (KUI_WATCH_MAX watched). Standalone (no desktop) the
 * runner looks every 50 ms. */
#define KUI_WATCH_MAX 8
int kui_watch(kui_app *app, int handle, uint32_t msg);
/* Stop watching: 0, or -ENOENT. */
int kui_unwatch(kui_app *app, int handle);
/* Whether `handle` is watched, and with which message (0: not). */
uint32_t kui_app_watching(const kui_app *app, int handle);

/* The panel's tray (Search, Music): up to KUI_TRAY_MAX icons, by the
 * app's own id (0 .. KUI_TRAY_MAX - 1). `icon` a picture in /res
 * ("" or NULL: the app's icon), `tooltip` UTF-8 (NULL: none). Clicks and
 * menu choices come as `msg`, with KUI_WHAT_TRAY or KUI_WHAT_TRAY_MENU.
 * Setting an id again changes it. 0, -EINVAL (id, msg 0, bad text),
 * -ENAMETOOLONG (icon KUI_TRAY_ICON_MAX or tooltip KUI_TRAY_TIP_MAX bytes
 * or more). The icons go when the app ends. */
#define KUI_TRAY_MAX       4
#define KUI_TRAY_ICON_MAX  48              /* bytes with the NUL: "music" = /res/music.bmp */
#define KUI_TRAY_TIP_MAX   96
#define KUI_TRAY_ITEMS_MAX 6
#define KUI_TRAY_LABEL_MAX 39           /* bytes with the NUL                 */
#define KUI_TRAY_ITEM_DISABLED  (1u << 0)   /* greyed: a line of information */
#define KUI_TRAY_ITEM_BOLD      (1u << 1)   /* what a left click does        */
#define KUI_TRAY_ITEM_SEPARATOR (1u << 2)   /* a line between groups         */
struct kui_tray_item {
    uint32_t    size;                   /* sizeof(struct kui_tray_item)       */
    uint32_t    flags;                  /* KUI_TRAY_ITEM_...                  */
    const char *label;                  /* UTF-8 (copied)                     */
};
int kui_tray_set(kui_app *app, uint32_t id, const char *icon, const char *tooltip,
                 uint32_t msg);
/* The icon's right-click menu, drawn by the desktop: 0 to
 * KUI_TRAY_ITEMS_MAX items (0: none; the right click is a KUI_WHAT_TRAY).
 * The icon must be set: -ENOENT. -EINVAL for a bad item, -ENAMETOOLONG
 * for a label of KUI_TRAY_LABEL_MAX bytes or more. */
int kui_tray_menu(kui_app *app, uint32_t id, const struct kui_tray_item *items, size_t count);
/* Take an icon away: 0, or -ENOENT. */
int kui_tray_remove(kui_app *app, uint32_t id);
/* Whether icon `id` is set, and with which message (0: not). */
uint32_t kui_app_tray(const kui_app *app, uint32_t id);

/* 1.2: FRAMES AND FULL SCREEN (a film, a game).
 *
 * kui_frames: while `msg` is not 0, update gets `msg` (KUI_WHAT_FRAME)
 * once for every frame the desktop composes, just before the main window
 * is drawn for it, with .value the time that frame is shown - so a film
 * picks the picture due then, and a game moves to where it is then. One
 * refresh, one message: nothing is queued up while the app is slow. 0
 * stops them; a still window costs nothing. Headless (a self-test)
 * nothing sends it - the test sends its own (kui_app_deliver).
 * kui_app_frames: the message asked for (0: none).
 *
 * kui_full_screen: the main window covers the whole screen (true), or
 * goes back to where it was (false); the new size comes as usual (a
 * KUI_TELL_SIZE element, kui_frame_points). The desktop may refuse:
 * then kui_app_full_screen says false again on the next turn.
 * kui_app_full_screen: what is asked now (headless: what was asked).
 * Both 0, or -EINVAL (no app). Neither is an element: no agent action
 * reaches them, only the program's own code. */
int      kui_frames(kui_app *app, uint32_t msg);
uint32_t kui_app_frames(const kui_app *app);
int      kui_full_screen(kui_app *app, bool on);
bool     kui_app_full_screen(const kui_app *app);

/* 1.8: AN ON-SCREEN KEYBOARD (December 2026; the Virtual Keyboard,
 * user/programs/vkeyboard; wm/protocol.h "THE ON-SCREEN KEYBOARD").
 *
 * kui_keyboard_window (in setup, before the window opens): the main
 * window never takes the keys - clicking it leaves them with the window
 * the person types into - and update gets `msg` (KUI_WHAT_KEY_TARGET)
 * each time the platform says where keys would go or why they can't. On
 * Kovalen only the system's own keyboard may have such a window: any
 * other program's window is refused (-EPERM, kui_run fails), since a
 * window that takes clicks without the keys is what a fake keyboard
 * would need.
 * kui_key_send: one key (a key code of abi/input.h; action as there: 1
 * press, 0 release, 2 repeat), sent on kui_run's next turn, in order; -EAGAIN
 * when KUI_KEYS_QUEUED wait, -EPERM without kui_keyboard_window. The
 * desktop decides whether it is typed (only the system's own keyboard,
 * the person present; refusals come back as KUI_WHAT_KEY_TARGET).
 * kui_dock: keep the bottom of the screen, height_points high, for the
 * main window (0: float again). kui_resize: ask for a new size of the
 * main window, in points (a hint the desktop holds inside the screen).
 * Headless (a self-test) nothing is sent: kui_app_keys_take hands the
 * queued keys to the test, oldest first, and kui_app_dock /
 * kui_app_resize_asked say what was asked. None is an element: no agent
 * action reaches them, only the program's own code. */
#define KUI_KEYS_QUEUED      64
#define KUI_DOCK_MAX_POINTS  2048
#define KUI_SIZE_MAX_POINTS  8192
struct kui_key_sent {
    uint32_t key;
    uint32_t action;                    /* 1 press, 0 release, 2 repeat      */
};
int      kui_keyboard_window(kui_app *app, uint32_t msg);
uint32_t kui_app_keyboard_window(const kui_app *app);
int      kui_key_send(kui_app *app, uint32_t key, uint32_t action);
size_t   kui_app_keys_take(kui_app *app, struct kui_key_sent *out, size_t max);
int      kui_dock(kui_app *app, int32_t height_points);
int32_t  kui_app_dock(const kui_app *app, uint32_t *serial);
int      kui_resize(kui_app *app, int32_t width_points, int32_t height_points);
uint32_t kui_app_resize_asked(const kui_app *app, int32_t *width_points,
                              int32_t *height_points);

/* 1.13: MOVING BY THE BODY (December 2026, K786; wm/protocol.h
 * WM_MOVE_START). kui_begin_move: from a KUI_TRACK element's DOWN or DRAG
 * message of the person's left button, ask the desktop to move window
 * `window` (0 the main one) with the pointer from where the press was,
 * as its title bar would, until the button is let go; the element gets
 * its UP (value 0) at once and nothing more of that drag. Sent on
 * kui_run's next turn; the desktop ignores it unless the person's press
 * in that window still holds the button. 0, -EINVAL (no such window), or
 * -EPERM when the message being handled is not the person's own left
 * button on an element (agents and the program can't move windows).
 * Headless nothing is sent: kui_app_move_asked says the window and the
 * serial (0: never asked). Not an element: no agent action reaches it. */
int      kui_begin_move(kui_app *app, uint32_t window);
uint32_t kui_app_move_asked(const kui_app *app, uint32_t *window);

/* 1.9: THE MAGNIFIER'S LENS (December 2026; the Magnifier app,
 * user/programs/magnifier; wm/protocol.h "THE MAGNIFIER").
 *
 * kui_magnifier (in setup): update gets `msg` (KUI_WHAT_MAGNIFIER) each
 * time the platform says what the lens shows or why not - the answer to
 * each ask and any change the person made (Super+Esc). kui_magnify: ask
 * for the lens on or off with a view of width x height pixels at
 * zoom_pct (100 = 1x .. 3200 = 32x); sent on kui_run's next turn, only
 * when it changed or the platform answered since the last ask (it may
 * have turned the lens off by itself); -EINVAL out of range, -EPERM
 * without kui_magnifier.
 * The desktop draws the lens; only the system's own Magnifier is
 * listened to. Headless (a self-test) nothing is sent:
 * kui_app_magnify_asked says what was asked and its serial. Not an
 * element: no agent action reaches it, only the program's own code. */
#define KUI_MAG_ZOOM_MIN     100u
#define KUI_MAG_ZOOM_MAX     3200u
#define KUI_MAG_WIDTH_MIN    100
#define KUI_MAG_WIDTH_MAX    1200
#define KUI_MAG_HEIGHT_MIN   60
#define KUI_MAG_HEIGHT_MAX   900
int      kui_magnifier(kui_app *app, uint32_t msg);
uint32_t kui_app_magnifier(const kui_app *app);
int      kui_magnify(kui_app *app, bool on, int32_t width, int32_t height, uint32_t zoom_pct);
uint32_t kui_app_magnify_asked(const kui_app *app, bool *on, int32_t *width, int32_t *height,
                               uint32_t *zoom_pct);

/* 1.9: SNIP (December 2026; the Snip app, user/programs/snip;
 * wm/protocol.h "SNIP").
 *
 * kui_snipper (in setup): update gets `msg` (KUI_WHAT_SNIP) with each
 * snip's answer. kui_snip: ask the desktop to let the person snip, its
 * bar starting at `mode` (KUI_SNIP_*), after delay_s seconds; sent on
 * kui_run's next turn; -EINVAL out of range, -EPERM without kui_snipper.
 * The desktop takes the picture and only from the person's own drag or
 * click; only the system's own Snip is listened to. Headless nothing is
 * sent: kui_app_snip_asked says what was asked and its serial. */
#define KUI_SNIP_RECTANGLE   0u
#define KUI_SNIP_WINDOW      1u
#define KUI_SNIP_SCREEN      2u
#define KUI_SNIP_DELAY_MAX   10u
int      kui_snipper(kui_app *app, uint32_t msg);
uint32_t kui_app_snipper(const kui_app *app);
/* 1.14: MEDIA SESSIONS (K1310 step 3; wm/protocol.h "MEDIA SESSIONS").
 * kui_media_listener (in setup): update gets `msg` (KUI_WHAT_MEDIA) for
 * each press of the app's media session's controls - on the desktop's
 * media island or a media key - and each refusal of what it sent. The app
 * publishes the session itself (Kovalen: wm_media_set, wm/wm.h); headless
 * nothing comes. -EINVAL for msg 0. */
int      kui_media_listener(kui_app *app, uint32_t msg);
uint32_t kui_app_media_listener(const kui_app *app);
/* 1.15: ENDED FROM OUTSIDE (audit 18 H1; docs/TOOLKIT.md section 6,
 * 1.15). kui_on_terminate (in setup, or later from update): when the
 * program is asked to end from outside - the system shutting down or
 * restarting, the person's End task in Task Manager (on Kovalen: SIGTERM,
 * docs/POWER.md) - update gets `msg` once (KUI_WHAT_TERMINATE, source
 * PROGRAM, which no element and no agent can send), on the UI thread, in
 * order with the rest. It is the app's moment to keep unsaved work
 * somewhere it is offered back (a recovery file): no dialog it opens will
 * be seen, and the shutdown kills a program that is still running about
 * 5 s after it asked. When update returns, the app ends as a close that
 * quits would (kui_run returns 0, or the code of a kui_quit update made).
 * Without it the platform's default applies (on Kovalen the program ends
 * at once, unsaved work lost). kui_run installs its own SIGTERM handler
 * for such an app (and puts the default back when it returns without one
 * having come); a program that doesn't call this keeps whatever SIGTERM
 * handling it set itself (Music has its own). -EINVAL for msg 0. */
int      kui_on_terminate(kui_app *app, uint32_t msg);
uint32_t kui_app_on_terminate(const kui_app *app);
int      kui_snip(kui_app *app, uint32_t mode, uint32_t delay_s);
uint32_t kui_app_snip_asked(const kui_app *app, uint32_t *mode, uint32_t *delay_s);

/*
 * SEVERAL WINDOWS (1.1, TK7; the owner's choice, 23 December 2026). An app
 * can open more windows than its main one (Search's settings): each has
 * its own elements, described by its own view from the app's one state,
 * and the same update, timers, posts, tasks and undo. A message from an
 * element of window n has .window = n. Every update describes every
 * window again (the state is shared; the diff keeps it cheap). Windows
 * are numbered from 1 and a number is never given twice while the app
 * runs. kui_run opens and closes the desktop's windows to match on its
 * next turn; headless (a self-test) the same calls work and
 * kui_window_frame / kui_window_event drive a window as kui_app_frame /
 * kui_app_event drive the main one.
 *
 * The main window can be hidden (kui_app_show(app, false)): it closes on
 * the desktop and the app runs on - with a tray icon, so the person can
 * bring it back - until kui_quit; shown again, it opens at its last size.
 * Its elements stay as they were.
 */
#define KUI_WINDOWS_MAX 4               /* besides the main window            */
struct kui_window_def {
    uint32_t    size;                   /* sizeof(struct kui_window_def)      */
    const char *title;                  /* UTF-8 (copied); NULL: ""           */
    const char *icon;                   /* /res picture (copied); NULL: the
                                           app's                              */
    int32_t     width, height;          /* points; 0: 480 x 360               */
    bool        resizable;
    kui_view_fn view;                   /* describes this window (required)   */
    /* The person closed it (its close button, Alt+F4): update gets this
     * (source PERSON, what KUI_WHAT_CLOSE, .window its number) and closes
     * it with kui_window_close, or not. 0: kui closes it. */
    uint32_t    close_msg;
};
/* Open a window: its number (1 or more), -EINVAL (no view, a bad title or
 * icon), -ENAMETOOLONG, -ENOSPC (KUI_WINDOWS_MAX open), -ENOMEM. It takes
 * the main window's theme, scale and the person's choices. */
int  kui_window_open(kui_app *app, const struct kui_window_def *def);
/* Close it: 0, or -ENOENT. Its elements go after the current update. */
int  kui_window_close(kui_app *app, uint32_t window);
bool kui_window_is_open(const kui_app *app, uint32_t window);
/* A window's elements (for kui_act, kui_rect_of, the meaning tree): 0 is
 * the main window's (kui_app_ui); NULL if it isn't open. */
kui_ui *kui_window_ui(kui_app *app, uint32_t window);
/* Its title while it runs, as kui_set_title; and to the front, as
 * kui_bring_to_front. 0, -ENOENT, or kui_set_title's errors. */
int  kui_window_set_title(kui_app *app, uint32_t window, const char *title);
int  kui_window_to_front(kui_app *app, uint32_t window);
/* The main window hidden (false) or shown (true): 0, or -EINVAL. */
int  kui_app_show(kui_app *app, bool shown);
bool kui_app_shown(const kui_app *app);
/* Headless: a frame of window n (as kui_app_frame), an event for it (as
 * kui_app_event), and the person's close (as kui_app_close). -ENOENT /
 * 0 / nothing when it isn't open. */
int      kui_window_frame(kui_app *app, uint32_t window, int32_t width, int32_t height);
uint32_t kui_window_event(kui_app *app, uint32_t window, const struct kui_event *e);
void     kui_window_closed_by_person(kui_app *app, uint32_t window);

/*
 * Follow the person's choices (K481; kui_run calls it, and tests do):
 * the theme becomes `system_theme` (the system's dark or light theme;
 * NULL: the built-in dark one) in their accent - unless the app gave its
 * own (kui_app_def.theme), which it keeps - and then, over either, their
 * text size and reduced motion; with .high_contrast (1.5) it is "High
 * contrast black" (kui_theme_builtin_high_contrast) instead, whatever
 * system_theme, the accent and the app's own theme are - the person's
 * need wins over the app's look; the scale becomes theirs unless the app
 * fixed one (kui_app_def.scale); the focus ring and the choices are
 * stored (kui_get_choices). The view is described again, and update gets
 * choices_msg. Returns the scale now in use, or -EINVAL (bad choices:
 * nothing changed).
 */
int kui_app_follow(kui_app *app, const struct kui_choices *c, const struct kui_theme *system_theme);

/* Inside update (or anywhere on the UI thread). */
void kui_quit(kui_app *app, int code);
/* The message being handled may be taken back (see UNDO above). 0, or
 * -EINVAL outside update, without a state_size, or after this update
 * called kui_undo or kui_redo (an Undo button's message is no step). */
int  kui_undoable(kui_app *app);
/* A timer: after `ms` (then every `ms` if repeat) a message `msg` with
 * value = the timer's id and source PROGRAM (AGENT, with its agent, when
 * started in update handling an agent's message: the agent's doing, as a
 * task's is; audit 15). The id (> 0), or -EINVAL
 * (ms 0 or more than a day, msg 0), -E2BIG (KUI_MAX_TIMERS running). */
#define KUI_MAX_TIMERS 32
int  kui_timer_start(kui_app *app, uint32_t msg, uint32_t ms, bool repeat);
/* Stop timer `id`; true if it was running. */
bool kui_timer_stop(kui_app *app, int id);
/* Send the app a message (msg, value, source PROGRAM) from any thread: it
 * is handled on the UI thread, in order. Posted in update handling an
 * agent's message, or by the work of a task such an update started, the
 * source is AGENT with that agent (audit 15). 0, -EINVAL (msg 0), -ENOSPC (256
 * waiting already). Only while the app runs: stop the threads that post
 * before it quits (kui_run frees what kui_post uses when it returns). */
int  kui_post(kui_app *app, uint32_t msg, int64_t value);
/* TASKS (TK8a): work that would hold the UI thread - reading a folder,
 * loading a picture, asking the network - runs on a worker thread, and its
 * result comes back to update as a message:
 *
 *     static int64_t load(void *data, const kui_task *task)
 *     {
 *         struct request *r = data;        // the program's, given at start
 *         for (...) {
 *             if (kui_task_cancelled(task))
 *                 return -ECANCELED;
 *             ... a piece of the work, into r ...
 *         }
 *         return r->count;                 // >= 0 a result, < 0 an error
 *     }
 *     int id = kui_task_start(app, MSG_LOADED, load, request);
 *
 * update then gets MSG_LOADED with .what KUI_WHAT_TASK, .value the work's
 * return and .last the id. The rules: the work runs on another thread, so
 * it touches only its own data and may call kui_post (progress, say) -
 * never the app's state, the ui or any other kui call; `data` belongs to
 * the program and must stay valid until the task's message arrives (it is
 * the sign the worker is done with it). kui_task_cancel asks a task to
 * stop - the work sees kui_task_cancelled and returns early - and its
 * message still comes, so the program knows when to free `data`.
 * kui_app_destroy (and so the end of kui_run) cancels every task and waits
 * for each worker to return; their messages are not delivered then. Start
 * and cancel only from the UI thread (update, or the code around
 * kui_app_*). A worker has 512 KiB of stack. */
typedef struct kui_task kui_task;
typedef int64_t (*kui_task_fn)(void *data, const kui_task *task);
#define KUI_MAX_TASKS 16
/* The task's id (> 0), or -EINVAL (msg 0, no work, the app quitting),
 * -E2BIG (KUI_MAX_TASKS running or waiting to be delivered), -ENOMEM or
 * -EAGAIN (no thread could be made). */
int  kui_task_start(kui_app *app, uint32_t msg, kui_task_fn work, void *data);
/* Ask task `id` to stop: 0, or -ENOENT (no such task, or it has already
 * returned: its message is on the way). */
int  kui_task_cancel(kui_app *app, int id);
/* In the work: true once the task was asked to stop. */
bool kui_task_cancelled(const kui_task *task);
/* Tasks started and not yet delivered. */
uint32_t kui_tasks_running(const kui_app *app);
/* Take back the last undoable step, or do again the last one taken back
 * (also from update: an Undo button). 0, or -ENOENT (nothing to undo /
 * redo). */
int  kui_undo(kui_app *app);
int  kui_redo(kui_app *app);
/* What the next undo (or redo) would take back: who did it. */
struct kui_undo_info {
    uint32_t size;                      /* sizeof(struct kui_undo_info)       */
    uint32_t msg;                       /* the message that made the step     */
    kui_id   element;
    uint32_t source;                    /* enum kui_source                    */
    uint32_t agent;
};
/* true and *out, or false if there is none. */
bool kui_undo_peek(const kui_app *app, bool redo, struct kui_undo_info *out);
kui_ui *kui_app_ui(kui_app *app);
/* The states kept for undo and redo (state_size bytes each, read-only):
 * how many there are, and up to `max` of them in out (out may be NULL).
 * For a binding that keeps more for a state than its bytes (kui-lua keeps
 * a Lua table for each): what is not here, nor the present, it may free. */
#define KUI_UNDO_STEPS      100      /* undo steps kept (and as many redo)  */
#define KUI_UNDO_STATES_MAX (2u * KUI_UNDO_STEPS)
uint32_t kui_undo_states(const kui_app *app, const void **out, uint32_t max);

/* Without a window (tests, --selftest): make the app, then describe a
 * frame of w x h pixels when it needs one (kui_app_frame: 0, or kui_end's
 * error; it does nothing when nothing changed), give it input
 * (kui_app_event: the kui_event bits) and time (kui_app_tick: timers,
 * posts - at most 64 a tick, then 0 ms to come back for the rest - and
 * the caret; the ms until it wants to be called again). The app's clock
 * only moves forward: an older time, from an event or a tick, is taken
 * as now. The platform layer (kui_run) does exactly this with a window. */
int      kui_app_create(const struct kui_app_def *def, kui_app **out);
void     kui_app_destroy(kui_app *app);
int      kui_app_frame(kui_app *app, int32_t width, int32_t height);
uint32_t kui_app_event(kui_app *app, const struct kui_event *e);
uint32_t kui_app_tick(kui_app *app, uint64_t now_ms);
/* The window's X: close_msg, or quitting. */
void     kui_app_close(kui_app *app);
/* A platform's message from outside the window (the file chooser's
 * answer): to update now, unless the app is done or inside update
 * (false: not delivered). */
bool     kui_app_deliver(kui_app *app, const struct kui_msg *m);
/* 1.15: the program was asked to end from outside (kui_on_terminate):
 * its msg to update (if it set one), then the app is done as kui_quit(app,
 * 0) makes it, keeping a code update gave. kui_run calls it for SIGTERM; a
 * self-test may. True if the app is done now; false when it was done
 * already or inside update (nothing happens then). */
bool     kui_app_terminate(kui_app *app);
/* 1.1 (TK7): a platform key event (on Kovalen a struct input_event, any
 * action, modifiers included), before kui translates it. When a
 * KUI_RAW_KEYS element has the keyboard it goes to update untouched
 * (KUI_WHAT_RAW_KEY with the element's msg, source PERSON) and true is
 * returned: give kui nothing more for it. Else false: translate it into
 * kui_events as usual. kui_run calls it for every key; a self-test may. */
bool     kui_app_raw_key(kui_app *app, const void *event, size_t size);
/* 1.1 (TK7; Kovalen only): the kui_key kui_run makes of a platform key
 * event (0: none - a character typed, a modifier), and its KUI_MOD_...
 * in *modifiers (NULL: not wanted). So a program that takes raw keys
 * checks its shortcuts once, the same way for both. */
uint32_t kui_key_of_event(const void *event, size_t size, uint32_t *modifiers);
/* Quitting (kui_quit or closed): true and its code. */
bool     kui_app_done(const kui_app *app, int *code);
/* Called (from any thread) when kui_post queued a message, so a sleeping
 * platform loop wakes; the platform sets it. */
void     kui_app_set_wake(kui_app *app, void (*wake)(void *user), void *user);

/* ---------------------------------- the catalogue and layout files -- */
/*
 * TK3b (TOOLKIT.md section 6c). THE CATALOGUE lists every element a view
 * can hold - each kind, and the conveniences built from them (a card, a
 * group, a tool bar) - with its properties (type, range, default, whether
 * a layout file may bind it to the program's state), its variants, what
 * its message carries, its states and its meaning-tree role. The
 * designer's panels, the documentation (docs/KUI_CATALOG.md, generated
 * from it and checked against it by the host tests) and the language
 * bindings read this one list, so they can't drift apart.
 */
enum kui_cat_type {
    KUI_CAT_INT = 1,                    /* a whole number in [min, max]       */
    KUI_CAT_BOOL,                       /* true or false                      */
    KUI_CAT_LENGTH,                     /* auto, *, N* (a share), N points, or
                                           a size token's name               */
    KUI_CAT_EDGES,                      /* N; X,Y; or L,T,R,B points          */
    KUI_CAT_COLOR,                      /* a colour token's name, #RRGGBB,
                                           #AARRGGBB or none                  */
    KUI_CAT_CHOICE,                     /* one of .choices                    */
    KUI_CAT_WORDS,                      /* any of .choices, space-separated   */
    KUI_CAT_TEXT,                       /* UTF-8 text                         */
    KUI_CAT_NAME,                       /* 1-63 of letters, digits, - and _   */
    KUI_CAT_SHORTCUT,                   /* keys as kui_shortcut_name writes them:
                                           "Ctrl+Shift+S", "F5"              */
};
/* A property's flags. */
#define KUI_CAT_BINDABLE  (1u << 0)     /* a layout file may give "{name}":
                                           the program's value, each frame   */
#define KUI_CAT_IDENTITY  (1u << 1)     /* names the element (its key): change
                                           it and the element is a new one   */
#define KUI_CAT_PART      (1u << 2)     /* only in a template's parts         */

struct kui_cat_prop {
    const char *name;                   /* "background": a file's attribute   */
    uint8_t     type;                   /* enum kui_cat_type                  */
    uint8_t     flags;                  /* KUI_CAT_BINDABLE ...               */
    int64_t     min, max;               /* KUI_CAT_INT                        */
    const char *choices;                /* CHOICE, WORDS: space-separated; the
                                           "variant" property's words are the
                                           element's own (.variants)         */
    const char *fallback;               /* the default, as a file writes it   */
    const char *summary;
};

/* What an element holds. */
enum kui_cat_content {
    KUI_CAT_EMPTY = 0,                  /* nothing                            */
    KUI_CAT_CHILDREN,                   /* other elements                     */
    KUI_CAT_LABEL,                      /* text: its label (or a text's text) */
};
/* An element's flags. */
#define KUI_CAT_CONTROL   (1u << 0)     /* drawn by a template: restylable    */
#define KUI_CAT_INPUT     (1u << 1)     /* takes the pointer and the keyboard */
#define KUI_CAT_CHECKABLE (1u << 2)     /* .checked means something           */
#define KUI_CAT_IN_FILES  (1u << 3)     /* a layout file may hold it (the rest
                                           need the program's data - pictures,
                                           a list's rows, a painter - and go
                                           in a <slot>)                       */
#define KUI_CAT_IS_PART   (1u << 4)     /* a template may use it as a part    */

struct kui_cat_element {
    const char *name;                   /* "button": a file's element name    */
    uint8_t     kind;                   /* enum kui_kind; 0: built from others */
    uint8_t     content;                /* enum kui_cat_content               */
    uint8_t     flags;                  /* KUI_CAT_CONTROL ...                */
    const char *role;                   /* in the meaning tree                */
    const char *variants;               /* .variant 0, 1, ... as words; NULL  */
    const char *message;                /* what .msg sends; NULL: none        */
    const char *summary;
    uint64_t    props;                  /* bit i: kui_catalog_props()[i]      */
    uint16_t    states;                 /* KUI_ST_... it is drawn in          */
};

/* FOR A DESIGNER (TK8a): how a property panel shows each property, and
 * every message each element sends with what it carries. */
enum kui_cat_group {                    /* the panel's sections               */
    KUI_CAT_G_IDENTITY = 1,             /* key, classes, template             */
    KUI_CAT_G_CONTENT,                  /* what it shows: text, mark, variant */
    KUI_CAT_G_VALUE,                    /* checked, value and its range       */
    KUI_CAT_G_BEHAVIOUR,                /* msg, disabled, focusable, multi    */
    KUI_CAT_G_LAYOUT,                   /* sizes, padding, alignment, places  */
    KUI_CAT_G_LOOK,                     /* colours, radius, fonts             */
    KUI_CAT_G_ACCESS,                   /* for people and agents: name, tooltip,
                                           shortcut, person-only             */
    KUI_CAT_G_PART,                     /* a template's parts only            */
};
enum kui_cat_editor {                   /* the editor that fits               */
    KUI_CAT_ED_NUMBER = 1,
    KUI_CAT_ED_TOGGLE,
    KUI_CAT_ED_LENGTH,
    KUI_CAT_ED_EDGES,
    KUI_CAT_ED_COLOR,                   /* a token picker, or a colour        */
    KUI_CAT_ED_CHOICE,
    KUI_CAT_ED_WORDS,
    KUI_CAT_ED_TEXT,
    KUI_CAT_ED_NAME,
    KUI_CAT_ED_SHORTCUT,                /* press the keys                     */
    KUI_CAT_ED_MESSAGE,                 /* one of the program's message names */
    KUI_CAT_ED_TEMPLATE,                /* one of the file's or ui's templates */
    KUI_CAT_ED_CLASSES,                 /* the file's or ui's classes         */
    KUI_CAT_ED_ELEMENT,                 /* another element, by its key        */
};
/* A hint's flags. Nothing a file gives is read-only; what kui alone
 * decides (an element's rectangle, its states, the focus) is not a
 * property: an inspector reads it from kui_meaning and kui_rect_of. */
#define KUI_CAT_H_STATE   (1u << 0)     /* the person changes it while the app
                                           runs: the element's message carries
                                           the new value, the program keeps it
                                           and gives it back next frame      */
#define KUI_CAT_H_DERIVED (1u << 1)     /* left out, kui works it out (.derived
                                           says how): show what kui uses     */
#define KUI_CAT_H_DATA    (1u << 2)     /* the program's data at run time (a
                                           list's count, a share's size): a
                                           designer previews a sample        */
struct kui_cat_hint {
    uint8_t     group;                  /* enum kui_cat_group                 */
    uint8_t     editor;                 /* enum kui_cat_editor                */
    uint8_t     flags;                  /* KUI_CAT_H_...                      */
    const char *derived;                /* KUI_CAT_H_DERIVED: from what       */
};
/* One message an element sends (with its .msg; KUI_WHAT_ ...). What each
 * field of kui_msg carries, NULL when it carries nothing. */
struct kui_cat_message {
    const char *element;                /* the element's name                 */
    uint8_t     what;                   /* KUI_WHAT_...                       */
    const char *when;                   /* what makes it happen               */
    const char *value;                  /* .value                             */
    const char *text;                   /* .text                              */
    const char *last;                   /* .last                              */
    const char *xy;                     /* .x and .y                          */
};

/* The lists (static; *count gets their length). */
const struct kui_cat_element *kui_catalog(uint32_t *count);
/* One hint per property, in kui_catalog_props' order. */
const struct kui_cat_hint *kui_catalog_hints(uint32_t *count);
/* The messages `element` sends (*count of them; none: NULL and 0), or with
 * element NULL every element's, grouped by element in kui_catalog's order. */
const struct kui_cat_message *kui_catalog_messages(const char *element, uint32_t *count);
const struct kui_cat_prop *kui_catalog_props(uint32_t *count);
/* By name, or NULL. */
const struct kui_cat_element *kui_catalog_find(const char *name);
/* 1.1 (K532): whether element `e` (from kui_catalog or kui_catalog_find)
 * takes property `prop` (an index into kui_catalog_props). Read it this
 * way rather than from .props: 1.0's mask is 64 bits and full, so later
 * properties are known only here. false for NULL or a number past the
 * catalogue's. */
bool kui_catalog_has(const struct kui_cat_element *e, uint32_t prop);
/* The names of the state bits (KUI_ST_...), in bit order, space-separated. */
const char *kui_catalog_states(void);

/*
 * LAYOUT FILES: what a designer saves and an app loads - an XML file (the
 * owner chose XAML's way) with the element tree of a view, and the style
 * classes and templates it uses:
 *
 *     <?xml version="1.0" encoding="UTF-8"?>
 *     <kui-layout version="1">
 *       <class name="big">
 *         <set when="hot" background="accent-hover"/>
 *       </class>
 *       <column key="main" pad="16" gap="8">
 *         <text key="title" font="title">{title}</text>
 *         <row gap="8">
 *           <button key="add" msg="add" classes="big">Add one</button>
 *           <button key="reset" msg="reset" disabled="{nothing}">Reset</button>
 *         </row>
 *         <slot key="rows" width="*" height="*"/>
 *       </column>
 *     </kui-layout>
 *
 * Attribute names are the catalogue's properties; values are written as
 * kui_cat_type says. "{name}" binds a property to the program's value
 * (struct kui_layout_binding; "{{" starts a literal "{"). A message is a
 * name the program maps to its number. Whatever needs the program's data
 * - a list's rows, a picture, a painter - goes in a <slot key="..."/>,
 * which the program fills with code. Keys starting "kui-" are the
 * toolkit's own. Text's white space at its ends is trimmed (write
 * text="..." to keep it). A file is input like any other: it
 * is checked completely when loaded (only a strict part of XML: no DTD,
 * no entities but the five and &#N;, UTF-8 only), every refusal says the
 * line and why, and a loaded layout can't make kui fail.
 */
typedef struct kui_layout kui_layout;
#define KUI_LAYOUT_VERSION     1
#define KUI_LAYOUT_FILE_MAX    (1024u * 1024u)
#define KUI_LAYOUT_ELEMENTS    8192     /* in one file, every kind together   */
#define KUI_LAYOUT_ATTRIBUTES  64       /* on one element                     */
#define KUI_LAYOUT_VALUE_MAX   4096     /* bytes in one attribute's value     */
#define KUI_LAYOUT_NAMES       256      /* different message names            */

/* Where and why a file was refused. */
struct kui_layout_error {
    uint32_t line, column;              /* 1-based; 0: the file as a whole    */
    char     message[128];
};

/* Read and check a file of `length` bytes. 0 and *out, or -EINVAL /
 * -E2BIG (a limit) / -ENOMEM with *err (may be NULL) saying where. */
int  kui_layout_load(const char *text, size_t length, kui_layout **out,
                     struct kui_layout_error *err);
void kui_layout_free(kui_layout *layout);
/* The file again, in the one canonical form (two-space indents, the
 * catalogue's order of attributes): loading it gives the same layout, and
 * saving that gives the same bytes. *out is malloc'd and NUL-ended; 0 or
 * -ENOMEM. */
int  kui_layout_save(const kui_layout *layout, char **out, size_t *length);
/* A file holding one template (a built-in one, for a designer to start
 * from), in the same form. */
int  kui_template_save(const struct kui_template *t, char **out, size_t *length);
/* A template the file defines, by name (for kui_template_add), or NULL. */
const struct kui_template *kui_layout_template(const kui_layout *layout, const char *name);

/* What the file's names mean in the program. */
struct kui_layout_msg {
    const char *name;                   /* msg="add"                          */
    uint32_t    msg;                    /* its number in update               */
};
struct kui_layout_binding {
    uint32_t size;                      /* sizeof(struct kui_layout_binding)  */
    const struct kui_layout_msg *msgs;
    uint32_t msg_count;
    void    *user;
    /* "{name}" of a text property: the text (kept until the next frame is
     * described), or NULL if the program has no such value */
    const char *(*text)(void *user, const char *name);
    /* ... of a number or true/false property: true and *value */
    bool (*number)(void *user, const char *name, int64_t *value);
    /* a <slot key="name">: describe its content (it is a column) */
    void (*slot)(void *user, kui_ui *ui, const char *name);
};

/* Give ui the file's classes and templates (once per ui, before the first
 * view; one file can be installed in any number of uis - a designer's
 * previews, a window opened twice). All or nothing: 0, or -EEXIST (a
 * class of that name is there already, or this file is installed in
 * this ui already), -E2BIG (no room for its classes or templates, or
 * KUI_MAX_LAYOUTS files installed), -ENOMEM, kui_template_add's error;
 * after an error the ui is as it was. */
int  kui_layout_install(kui_ui *ui, kui_layout *layout);
/* Describe the file's view into the frame being built (between kui_begin
 * and kui_end), where the program calls it. 0, or -ENOENT when a message,
 * a bound value or a template wasn't there (the rest is described: the
 * element sends nothing, the value is the file's or empty, the built-in
 * look is used), -EINVAL (no binding where the file needs one). */
int  kui_layout_view(kui_ui *ui, const kui_layout *layout, const struct kui_layout_binding *b);

/* THE PREVIEW (TK8c; TOOLKIT.md section 6c): a layout file drawn headless
 * without its app, as a designer shows it - in a theme, at a scale, into
 * a surface of any size. It never runs an app's code: "{name}" values
 * come from the samples (text as given; a number or true/false property
 * takes "12", "true", "false"), or stay the file's own when there is no
 * sample; messages go nowhere; each <slot> is drawn as a placeholder
 * reading "slot NAME". The names with no sample (or a sample that isn't
 * a number where one is needed) are put in `missing`, space-separated
 * (at most 16; NULL: not wanted). 0, or -EINVAL (bad options; scale
 * outside 50-400), -ENOMEM, kui_layout_install's error (the file is
 * installed into the preview's own ui, so any number of previews of one
 * file can be drawn), kui_end's. */
struct kui_preview_sample {
    const char *name;                   /* "count"                            */
    const char *value;                  /* "3"                                */
};
struct kui_preview {
    uint32_t size;                      /* sizeof(struct kui_preview)         */
    const struct kui_theme *theme;      /* NULL: the built-in dark theme      */
    uint32_t scale;                     /* percent; 0: 100                    */
    const struct kui_preview_sample *samples;
    uint32_t sample_count;
    char    *missing;                   /* out; NULL: not wanted              */
    size_t   missing_size;
};
int  kui_layout_preview(kui_layout *layout, const struct kui_preview *p, struct gfx_surface *s);

/* ---------------------------------------------- elements by name (TK6) --
 * What a language binding uses (Lua's kui-lua; C# later): one element of
 * the catalogue, by its name ("column", "button", "card", "list" ...), with
 * its properties as text, exactly as a layout file's attributes take them
 * (the same parser, the same checks, the same words), described into the
 * frame being built:
 *
 *     struct kui_attr a[] = { { "key", "add" }, { "variant", "primary" },
 *                             { "text", "Add one" } };
 *     kui_element(ui, "button", a, 3, MSG_ADD, NULL, why, sizeof why);
 *
 * The element's text (a label's or a button's) is the "text" property.
 * A message is the program's number (`msg`), not a property: "msg" is
 * refused, as is "slot" (a binding calls its own code where a file needs
 * a slot). 1.1 (K489): "template" names one of this ui's templates - a
 * layout file's installed here (kui_layout_install), or the program's own
 * (kui_template_add) - the last added first; a name the ui has none of
 * is refused. "classes" are the ui's classes, as in a file.
 * "anchor" names the key of an element already described in this frame
 * (the last one with that key). Elements a file can't hold are refused,
 * except a list, its items and cells: "list" fills out->range with the
 * items in sight (kui_list_open), which the binding then describes.
 * out->id is the element's id, as messages (kui_msg.element) name it. Values are
 * literal: "{name}" is plain text here. The strings are the caller's and
 * are copied where kept.
 *
 * Returns KUI_ELEMENT_LEAF (nothing to close), KUI_ELEMENT_OPEN (its
 * children follow, then kui_element_close), KUI_ELEMENT_SHUT (a shut
 * expander: no children and no close), or -EINVAL with the reason in why
 * (nothing was added and the frame is not spoilt), -EBUSY outside
 * kui_begin/kui_end, -E2BIG past KUI_MAX_DEPTH open elements. */
struct kui_attr {
    const char *name;                   /* "variant"                          */
    const char *value;                  /* "primary"                          */
};
#define KUI_ELEMENT_LEAF  0
#define KUI_ELEMENT_OPEN  1
#define KUI_ELEMENT_SHUT  2
#define KUI_ELEMENT_ATTRS KUI_LAYOUT_ATTRIBUTES     /* at most, on one element */
/* What kui_element gives back besides its return (out may be NULL). */
struct kui_element_out {
    kui_id           id;                /* the element's id (0: none added)   */
    struct kui_range range;             /* a list's items in sight            */
};
int  kui_element(kui_ui *ui, const char *element, const struct kui_attr *attrs,
                 uint32_t count, uint32_t msg, struct kui_element_out *out, char *why,
                 size_t why_size);
/* Close the last element kui_element opened: 0, or -EINVAL (none open; the
 * frame fails, as an unmatched kui_close does). */
int  kui_element_close(kui_ui *ui);

/* Drop everything this frame has described so far and start it again, at
 * the same size (for a binding whose script's view failed half way: its
 * failure page then fills the window alone). -EBUSY outside a frame. */
int  kui_restart(kui_ui *ui);

#endif
