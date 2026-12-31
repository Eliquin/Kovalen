/*
 * app.h - KCalculator's window: its state (both views and what is open),
 * its messages, and the pieces the views share. docs/KCALCULATOR.md has
 * the person's description; the files:
 *
 *   kcmath.c   complex numbers on LibBF (precision, branches, errors)
 *   expr.c     the edited expression as tokens
 *   eval.c     the parser and evaluator
 *   calculus.c ∫, d/dx, lim, SOLVE
 *   numfmt.c   how numbers are written
 *   consts.c   CODATA 2022 constants, unit conversions
 *   sci.c      the Scientific view's machine (keys, modes, memory)
 *   stat.c     STAT: the statistics and regressions, 256-bit
 *   table.c    TABLE: f(X) from a start to an end by a step
 *   history.c  the one history both views share (and its file's form)
 *   keep.c     the history and expressions kept across restarts
 *   look.c     colours, signs and labels both views draw
 *   basic.c    the Basic view: today's Calculator (its engine is
 *              user/programs/calc/engine.c, compiled in)
 *   sciview.c  the Scientific view, portrait and landscape
 *   app.c      the header (the view drop-down), menus, dialogs, the
 *              keyboard, the clipboard, the remembered settings
 *   main.c     starts it; selftest.c is `kcalc --selftest`
 */
#ifndef KCALC_APP_H
#define KCALC_APP_H

#include "kovalen.h"
#include "kui/kui.h"
#include "../../programs/calc/calc.h"
#include "sci.h"

#define KC_MIN_WIDTH        300
#define KC_MIN_HEIGHT       460
#define KC_WIDE_WIDTH       760     /* landscape (keys in 11 columns and the
                                       history beside) from this width on */
#define KC_BASIC_HISTORY_W  560     /* the Basic view's history panel     */
#define KC_HEADER_H         38
#define KC_MARGIN           10
#define KC_GAP              6
#define KC_RADIUS           8
#define KC_FLASH_MS         110

enum kc_view { KC_VIEW_BASIC, KC_VIEW_SCIENTIFIC };

/* What pop-up is open (one at a time). */
enum kc_layer {
    L_NONE, L_VIEWS, L_MENU, L_DRG, L_FORMAT, L_VARIABLES, L_HISTORY, L_CONSTANTS,
    L_CONVERSIONS, L_OTHER, L_SI, L_COMPARE, L_STAT, L_INFO, L_WORD, L_TABLE,
};

/* Messages (kui_msg.msg). */
enum {
    MSG_KEYS = 1,                   /* typing no element used               */
    MSG_FLASH_END,
    MSG_KEEP_SAVE,                      /* keep.c's debounced save          */
    MSG_VIEW_OPEN,                  /* the drop-down                        */
    MSG_HISTORY_BUTTON,
    MSG_MORE,                       /* ⋯                                     */
    MSG_LAYER,                      /* a pop-up dismissed (KUI_WHAT_CLOSE)  */
    MSG_CLOSE,                      /* standalone: our own close button     */
    MSG_COPY, MSG_PASTE,
    MSG_CLEAR_HISTORY,
    MSG_INFO,
    MSG_FORMAT_DIGITS,              /* the format dialog: value = digits    */
    MSG_FORMAT_GROUPS,              /* value = on                           */
    MSG_FORMAT_DONE,                /* value 1 OK, 0 Cancel                 */
    MSG_STAT_ADD, MSG_STAT_ADD_XY, MSG_STAT_CLEAR,
    MSG_INFO_COPY,
    MSG_STAT_FIT_OPEN,              /* the regression drop-down             */
    MSG_STAT_FIT_CLOSE,             /* its list dismissed                   */
    MSG_TABLE_START,                /* TABLE's fields: start, end, step     */
    MSG_TABLE_END,
    MSG_TABLE_STEP,
    MSG_TABLE_MAKE,
    MSG_TABLE_COPY,
    MSG_FORMAT_NOTATION = 60,       /* + enum kc_notation                   */
    MSG_BASIC_KEY = 100,            /* + enum calc_key                      */
    MSG_BASIC_TYPED = 150,          /* + enum calc_key (flashes)            */
    MSG_BASIC_HISTORY = 200,        /* + index in the shared history        */
    MSG_SCI_KEY = 300,              /* + enum sci_key                       */
    MSG_SCI_TYPED = 400,            /* + enum sci_key (flashes)             */
    MSG_SCI_HISTORY = 500,          /* + index                              */
    MSG_STAT_REMOVE = 600,          /* + index                              */
    MSG_STAT_INSERT = 900,          /* + enum sci_stat                      */
    MSG_STAT_FIT = 950,             /* + enum sci_fit: a regression chosen  */
    MSG_PICK = 1000,                /* + enum kc_pick: a menu's item        */
    MSG_TABLE_INSERT = 2000,        /* + row: its f(X) into the expression  */
};

/* What a menu item does (MSG_PICK + this). Ranges hold an index. */
enum kc_pick {
    PICK_VIEW = 0,                  /* + enum kc_view                       */
    PICK_ANGLE = 10,                /* + enum kc_angle                      */
    PICK_COMPLEX = 20,
    PICK_FORMAT, PICK_WORD_MENU, PICK_COPY, PICK_PASTE,
    PICK_CLEAR_VARIABLES, PICK_CLEAR_HISTORY, PICK_ABOUT, PICK_KEEP,
    PICK_WORD = 40,                 /* + bits / 8 (1, 2, 4, 8)              */
    PICK_MARK = 60,                 /* 0 °, 1 ʳ, 2 ᵍ (→DRG)                 */
    PICK_STORE = 70,                /* 0 X, 1 Y, 2 M                        */
    PICK_INSERT_VAR = 80,           /* 0 X, 1 Y, 2 M, 3 Ans                 */
    PICK_COMPARE = 100,             /* + 0..5: = ≠ < > ≤ ≥                  */
    PICK_OTHER = 120,               /* + index in other_items               */
    PICK_SI = 200,                  /* + enum kc_si                         */
    PICK_CONSTANT = 300,            /* + index                              */
    PICK_CONVERSION = 500,          /* + index                              */
    PICK_END = 900,
};

struct basic_state {
    struct calc calc;                   /* its own history is not shown: both
                                           views show sci's (K945)            */
    bool line_from_sci;                 /* the expression line was recalled
                                           from a Scientific line: drawn in
                                           KCalculator's font                 */
};

struct kc_app {
    enum kc_view view;
    struct basic_state basic;
    struct sci sci;

    enum kc_layer layer;
    kui_id anchor;                  /* what the open pop-up hangs from      */
    uint32_t generation;            /* a new pop-up: a new key              */
    bool history_hidden;            /* landscape: the panel put away        */
    int32_t view_w[2], view_h[2];   /* each view's last window size, points
                                       (0: not shown yet in this run)       */

    /* STAT's regression list, open over its dialog, and its drop-down */
    bool stat_fit_open;
    kui_id stat_fit_anchor;

    /* the format dialog's choice while it is open */
    struct kc_format format_draft;

    bool shift_typed;               /* SHIFT came from the keyboard (F2): it
                                       applies to the next typed key; one
                                       from the screen doesn't change what
                                       a typed character means              */
    char typed_note[128];           /* "There is no key for ...": the text
                                       sci.message points at                */
    int flash;                      /* a typed key shown pressed: MSG_ id   */
    int flash_timer;
    bool standalone;                /* no desktop: our own close button     */
    bool selftest;                  /* nothing is saved (but keep.c's own
                                       round trip, in keep_folder)          */
    /* K946: the history and the expressions kept after closing (keep.c) */
    bool keep;                      /* "Keep history after closing"         */
    const char *keep_folder;        /* SETTINGS_FOLDER; the selftest's own  */
    int keep_timer;                 /* a save soon (debounced)              */
    uint32_t kept_generation;       /* the history as last saved            */
    uint64_t kept_state;            /* a hash of the expressions saved      */
    const char *about;              /* the About text, when it is shown     */
};

void kc_app_init(struct kc_app *a, bool standalone, bool selftest);
void kc_app_end(struct kc_app *a);
int  kc_app_setup(kui_ui *ui);
void kc_view(kui_ui *ui, const void *state, void *user);
void kc_update(kui_app *app, void *state, const struct kui_msg *m, void *user);

/* The remembered settings (domain "kcalc"): the view, the modes, the
 * format, X, Y, M and Ans. */
void kc_prefs_load(struct kc_app *a);
/* keep.c (K946): the history's file, KC_KEEP_FILE in a->keep_folder.
 * Load: 0 (also when there is none), or -errno and the history unchanged
 * (-EFBIG, -EINVAL for a file that is not ours). Save: written whole, in one
 * step (file_save_atomic). Forget: the file removed (none is fine). */
#define KC_KEEP_FILE  "kcalc-history.txt"
#define KC_KEEP_MS    1500              /* a save this long after a change */
int kc_keep_load(struct kc_app *a);
int kc_keep_save(const struct kc_app *a);
int kc_keep_forget(const struct kc_app *a);
/* app.c: keep everything due now; the kept expressions read back (each
 * checked); the hash that tells them changed */
void     kc_keep_now(struct kc_app *a);
void     kc_keep_state_load(struct kc_app *a, const char *expression, const char *basic_value,
                            const char *basic_line);
uint64_t kc_keep_state_hash(const struct kc_app *a);
void kc_prefs_save(const struct kc_app *a);
/* How X, Y, M and Ans are kept: kc_variable_text writes the plain 40-digit
 * text; kc_variable_from_text reads it back, refusing anything but a
 * number (no variables, functions or constants: a damaged or edited
 * settings file can't make KCalculator compute at start). */
bool kc_variable_text(const kc_num *v, char *out, size_t size);
bool kc_variable_from_text(struct kc_env *env, const char *text, kc_num *out);

/* --- look.c ------------------------------------------------------------ */

struct kc_palette {
    uint32_t window, display, display_border;
    uint32_t digit[3], function[3];     /* normal, hover, pressed            */
    uint32_t key_border;                /* 0: none (high contrast: white)    */
    uint32_t text, text_2, text_3, text_pressed, text_disabled;
    uint32_t accent, accent_text, on_accent, accent_pressed;
    uint32_t warning;                   /* AC and backspace                  */
    uint32_t chip;                      /* a mode chip's face                */
    uint32_t pill;                      /* the base conversions' pills       */
    uint32_t sidebar, panel_line, hover, pressed;
    bool high_contrast;
};
/* The colours for the theme being drawn (dark, light, high contrast), the
 * accent the person chose. */
void kc_palette_make(struct kc_palette *p, const struct kui_theme *theme, bool dark);

/* A key's label in a little markup: x^{−1} (superscript), log_{10}
 * (subscript), {BACK} {LEFT} {RIGHT} {MTRX} {ANG} {REC} (drawn signs). The
 * width at `size` pixels and the drawing, centred on (cx, cy). */
int32_t kc_label_width(const char *label, int32_t size);
void    kc_label_draw(struct gfx_surface *s, const char *label, int32_t size, float cx, float cy,
                      uint32_t color, bool bold);

/* Text with the signs the fonts lack drawn (∠ and √ over a bar are not
 * needed: kcalc_sans has √): width and drawing at the line box (x, y). */
int32_t kc_text_width(const struct gfx_font *f, const char *text, size_t len);
int32_t kc_text_draw(struct gfx_surface *s, const struct gfx_font *f, int32_t x, int32_t y,
                     const char *text, size_t len, uint32_t color);

void kc_draw_backspace(struct gfx_surface *s, float cx, float cy, float size, uint32_t color);
void kc_draw_clock(struct gfx_surface *s, float cx, float cy, float r, uint32_t color);
void kc_draw_dots(struct gfx_surface *s, float cx, float cy, float scale, uint32_t color);
void kc_draw_info(struct gfx_surface *s, float cx, float cy, float r, uint32_t color,
                  const struct gfx_font *f);
void kc_draw_bin(struct gfx_surface *s, float cx, float cy, uint32_t color);

/* A version number for a painter. */
uint64_t kc_hash(uint64_t h, const char *text);

/* The header both views share: the view drop-down, the history and ⋯
 * buttons. history_button: shown (portrait, or the panel put away). */
void kc_header(kui_ui *ui, const struct kc_app *a, bool history_button);

/* --- basic.c ------------------------------------------------------------ */
int  basic_templates(kui_ui *ui);
void basic_view(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h);
void basic_press(struct kc_app *a, enum calc_key key);
/* Recall line `index` of the shared history in the Basic view (a line it
 * can't take does nothing: the list greys it). */
void basic_recall(struct kc_app *a, int index);
/* The Basic key a key typed means (CALC_KEY_COUNT: none). */
enum calc_key basic_key_for_key(int64_t key, int64_t mods);
enum calc_key basic_key_for_char(char ch);

/* --- sciview.c ---------------------------------------------------------- */
void sci_view(kui_ui *ui, const struct kc_app *a, int32_t w, int32_t h);
/* The history's entries (the landscape panel, the portrait dialog). */
void sci_history_list(kui_ui *ui, const struct kc_app *a, bool for_basic);
/* The label (with markup) and the person's name of a key, plain and
 * shifted. */
const char *sci_key_label(enum sci_key k, bool shifted);
/* A key's name as pressing it now acts (SHIFT, hyp). */
const char *sci_key_name(const struct sci *s, enum sci_key k);

/* The OTHER menu's items. */
struct kc_other_item {
    const char *label, *name;
    enum kc_tok kind;
    int slots;                          /* a function's arguments (0: a sign;
                                           -1: show the result as r∠θ)        */
};
extern const struct kc_other_item kc_other_items[];
extern const int kc_other_count;

#endif
