/*
 * paint.h - the pieces of Paint, the Kovalen picture editor, and how they
 * fit together.
 *
 * Paint is a simple bitmap editor in the spirit of the classic desktop
 * paint programs: one picture, a tool bar of drawing tools, two colours
 * (left button = colour 1, right button = colour 2), undo, and BMP files.
 * Like Notepad it is split in two halves:
 *
 *   THE PICTURE CORE (no window, no drawing of the user interface - the
 *   self-test exercises all of it)
 *     image.c     the picture's memory, the size limits, and whole-picture
 *                 changes: crop, canvas size, resize, skew, rotate, flip.
 *     history.c   undo and redo, memory-bounded: a step keeps only the
 *                 64x64 TILES it changed, and undo SWAPS them back.
 *     raster.c    putting pixels on the picture: lines, brushes, shapes,
 *                 the flood fill, text. Every pixel goes through one span
 *                 function that tells the history first.
 *     select.c    the selection: rectangle or free-form, floating pixels
 *                 that can be moved, resized, copied, deleted.
 *     colors.c    colour conversions (RGB <-> HSV, "#RRGGBB") and the
 *                 palette.
 *     fileio.c    opening and SAFELY saving BMP files, and the clipboard.
 *     selftest.c  `paint --selftest`.
 *
 *   THE USER INTERFACE
 *     view.c      the workspace: zoom, scrolling, coordinate maps between
 *                 the window and the picture, drawing the visible part.
 *     tools.c     what the mouse does with each tool: strokes, shapes
 *                 that stay adjustable, the text box, picking, zooming.
 *     toolbar.c   the tool bar ("ribbon-lite") and its icons.
 *     chrome.c    the menu bar and menus, the status bar.
 *     dialogs.c   message boxes and the forms: open/save path, picture
 *                 properties, resize and skew, edit colours.
 *     main.c      the program: arguments, the event loop, the commands
 *                 and their keyboard shortcuts.
 *
 * THE PICTURE is a gfx surface (gfx/gfx.h) whose pixels are always opaque
 * (alpha 255), so premultiplied and straight colours are the same and a
 * pixel can be compared, copied and saved as it is. Images with
 * transparency are put on white when opened.
 *
 * ERRORS follow the Kovalen convention: 0 or a negative -E... code.
 * Nothing in the core aborts: running out of memory or a picture that is
 * too big is reported and leaves the picture exactly as it was.
 */
#ifndef PAINT_H
#define PAINT_H

#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/bmp.h"
#include "gfx/image.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "settings.h"
#include "clipboard.h"
#include "look/look.h"

/* ------------------------------------------------------------ limits -- */

/*
 * The biggest picture Paint edits. A pixel is 4 bytes, so the largest
 * allowed picture is 128 MiB of memory; undo and the file buffer need
 * more on top. Bigger pictures are refused with a message, never
 * half-loaded.
 */
#define PAINT_MAX_SIDE      8192
#define PAINT_MAX_PIXELS    (32u * 1024 * 1024)
/* The biggest BMP file Paint reads: a 32-bit file of the largest picture. */
#define PAINT_MAX_FILE      ((uint64_t)PAINT_MAX_PIXELS * 4 + 64 * 1024)

/* Undo keeps at most this many steps and bytes; older steps are dropped. */
#define HISTORY_MAX_STEPS   100
#define HISTORY_MAX_BYTES   (160u * 1024 * 1024)

/* Undo stores pictures in square tiles of this many pixels a side. */
#define TILE        64
#define TILE_SHIFT  6

/*
 * Every big allocation of the core goes through these, so the self-test
 * can make "the next N allocations fail" and check that running out of
 * memory is always handled (paint_fail_after = how many more succeed;
 * -1 = never fail).
 */
extern int paint_fail_after;
void *paint_malloc(size_t size);
int   paint_surface_alloc(struct gfx_surface *s, int32_t width, int32_t height);

/* --------------------------------------------- the picture (image.c) -- */

/* Is width x height a picture Paint can hold? 0, or -EFBIG / -EINVAL. */
int  image_size_ok(int64_t width, int64_t height);
/* A new picture filled with `color` (opaque). */
int  image_new(struct gfx_surface *out, int32_t width, int32_t height, uint32_t color);
/* A copy of rectangle r of src (cut to src) - also for crop. */
int  image_copy_rect(const struct gfx_surface *src, struct gfx_rect r, struct gfx_surface *out);
/* src on a new canvas of width x height: top-left kept, new area `fill`. */
int  image_canvas_size(const struct gfx_surface *src, int32_t width, int32_t height,
                       uint32_t fill, struct gfx_surface *out);
/* src stretched to width x height (smooth when shrinking, sharp when
 * enlarging by a whole factor, smooth otherwise). */
int  image_resized(const struct gfx_surface *src, int32_t width, int32_t height,
                   struct gfx_surface *out);
/* src skewed by angles in degrees (-89..89): horizontally (rows slide
 * sideways) and then vertically. The picture grows to hold it all; the
 * uncovered corners are `fill`. */
int  image_skewed(const struct gfx_surface *src, int32_t h_degrees, int32_t v_degrees,
                  uint32_t fill, struct gfx_surface *out);

enum transform {
    XFORM_ROTATE_RIGHT,             /* 90 degrees clockwise              */
    XFORM_ROTATE_LEFT,              /* 90 degrees anticlockwise          */
    XFORM_ROTATE_180,
    XFORM_FLIP_VERTICAL,            /* upside down                       */
    XFORM_FLIP_HORIZONTAL,          /* mirror                            */
};
int  image_transformed(const struct gfx_surface *src, enum transform t, struct gfx_surface *out);

/* Make every pixel opaque, putting transparent ones on white (for
 * pictures opened from 32-bit files and pasted ones). */
void image_flatten(struct gfx_surface *s);

/* -------------------------------------------- undo/redo (history.c) -- */

/*
 * HOW UNDO WORKS
 * A step is opened before an operation changes the picture. Every
 * drawing function first TOUCHES the area it will change: for each 64x64
 * tile touched for the first time in this step, a copy of its pixels as
 * they were is saved. When the operation ends, the step is closed and
 * pushed on the undo list. So a stroke across a 4000x3000 picture keeps
 * only the few tiles it crossed - not another 48 MB copy.
 *
 * Undo SWAPS each saved tile with the picture's: the picture gets its old
 * pixels back, and the step now holds the new ones - exactly what redo
 * needs, so redo is the same swap again. One copy serves both ways.
 *
 * Changes of the picture's size (crop, canvas size, resize, rotate) keep
 * the whole other picture instead, and undo swaps the two pictures.
 *
 * LIVE OPERATIONS (a shape being dragged, a selection being moved, the
 * text box) draw on the real picture too, and before each new preview
 * put back the tiles the previous one drew (history_restore_drawn): the
 * saved copies are exactly the pixels from before the step.
 *
 * MEMORY: at most HISTORY_MAX_STEPS steps and HISTORY_MAX_BYTES; the
 * oldest steps are dropped first. If even then a tile can't be saved,
 * the touch fails: a live operation then draws nothing there (it could
 * not be taken back), any other one goes ahead without undo and the
 * user is told (history->lost).
 */
struct tile_copy {
    uint32_t  index;                /* tile number: ty * tiles_x + tx      */
    uint32_t *pixels;               /* TILE * TILE pixels                   */
};

enum step_kind { STEP_TILES, STEP_PICTURE };

struct step {
    enum step_kind    kind;
    char              name[24];     /* "Pencil": the menu says "Undo Pencil" */
    struct tile_copy *tiles;        /* STEP_TILES                           */
    size_t            count, capacity;
    int32_t           width, height;    /* the picture's size for the tiles */
    struct gfx_surface picture;     /* STEP_PICTURE: the other picture      */
    size_t            bytes;        /* memory it holds                      */
};

struct history {
    struct step *steps;             /* [0, position) undo, the rest redo    */
    size_t       count, capacity, position;
    size_t       bytes;             /* held by all steps                    */
    /* The position at the last save; saved_lost: it can't be reached. */
    size_t       saved_position;
    bool         saved_lost;
    /* The same for the state written to a file the file chooser has not
     * put in place yet (history_mark_written). */
    size_t       written_position;
    bool         written_lost;

    /* The step being built. */
    bool         open;
    struct step  current;
    uint32_t    *slot;              /* per tile: index in current.tiles, or NONE */
    uint32_t    *drawn;             /* tiles drawn since the last restore   */
    size_t       drawn_count;
    uint8_t     *drawn_bit;         /* per tile: in `drawn`                 */
    int32_t      tiles_x, tiles_y;  /* of the picture the maps are for      */
    bool         lost;              /* undo memory ran out in this step     */
    bool         live;              /* this step's drawing is a preview     */
};

void history_init(struct history *h);
void history_free(struct history *h);
/* Forget every step (a new picture was opened). */
void history_clear(struct history *h);
/* Open a step named `name` for `img`. live: see above. -ENOMEM if the
 * tile maps can't be made (then nothing may be drawn). */
int  history_begin(struct history *h, const struct gfx_surface *img, const char *name, bool live);
/* About to change rectangle r of img: save the tiles not saved yet. 0, or
 * -ENOMEM (the caller decides: see MEMORY above). */
int  history_touch(struct history *h, const struct gfx_surface *img, struct gfx_rect r);
/* The pixel at (x, y) as it was before the step (for the marker, whose
 * strokes must not darken where they cross themselves). */
uint32_t history_original(const struct history *h, const struct gfx_surface *img, int32_t x,
                          int32_t y);
/* Put back the tiles drawn since the last restore (live previews). */
void history_restore_drawn(struct history *h, struct gfx_surface *img);
/* Close the step: keep it (if it changed anything) / undo it entirely. */
void history_commit(struct history *h);
void history_cancel(struct history *h, struct gfx_surface *img);
/* A size-changing operation: *img becomes `next` (which history now
 * owns, as the picture), the old picture is kept for undo. */
void history_replace_picture(struct history *h, struct gfx_surface *img,
                             struct gfx_surface *next, const char *name);
/* Undo / redo one step: 0, or 1 if there was none. */
int  history_undo(struct history *h, struct gfx_surface *img);
int  history_redo(struct history *h, struct gfx_surface *img);
bool history_can_undo(const struct history *h);
bool history_can_redo(const struct history *h);
const char *history_undo_name(const struct history *h);
const char *history_redo_name(const struct history *h);
/* The picture now matches its file / does it? */
void history_mark_saved(struct history *h);
/* The picture as it is now was written to a file that becomes "saved"
 * later (the file chooser's commit); then mark_saved_written makes THAT
 * state the saved one, whatever was drawn meanwhile. */
void history_mark_written(struct history *h);
void history_mark_saved_written(struct history *h);
bool history_modified(const struct history *h);

/* ------------------------------------------- drawing (raster.c) -- */

/*
 * A drawing TARGET: the picture plus its history. Every pixel is drawn
 * through raster_span(), which touches the history first. `clip` limits
 * drawing further (the canvas by default).
 */
enum ink_kind {
    INK_SOLID,                      /* replace the pixels with `color`     */
    INK_MARKER,                     /* see-through: over the ORIGINAL
                                       pixels, so a stroke doesn't darken
                                       where it crosses itself            */
};

struct target {
    struct gfx_surface *img;
    struct history     *hist;       /* NULL: no undo (scratch pictures)    */
    struct gfx_rect     clip;
    enum ink_kind       ink;
    uint32_t            color;      /* straight, opaque                     */
    uint32_t            alpha;      /* INK_MARKER: 0-255                    */
    int                 error;      /* the first touch that failed         */
};

void target_init(struct target *t, struct gfx_surface *img, struct history *hist);
/* About to change rectangle r some other way (text is drawn by the gfx
 * library): touch the history. False: don't draw (see MEMORY). */
bool raster_prepare(struct target *t, struct gfx_rect r);

/* One row of pixels [x0, x1] (inclusive, any order) at y. */
void raster_span(struct target *t, int32_t x0, int32_t x1, int32_t y);
void raster_pixel(struct target *t, int32_t x, int32_t y);
void raster_fill_rect(struct target *t, struct gfx_rect r);

/* The pen tips (brushes) a stroke is drawn with. */
enum tip {
    TIP_SQUARE,                     /* pencil, eraser                      */
    TIP_ROUND,                      /* brush, thick outlines               */
    TIP_SLASH,                      /* calligraphy: a thin "/" nib          */
    TIP_BACKSLASH,                  /* calligraphy: a thin "\" nib          */
};
/* One dab of the tip, centred on (x, y), `size` pixels across. */
void raster_stamp(struct target *t, enum tip tip, int32_t size, int32_t x, int32_t y);
/* A straight stroke from (x0, y0) to (x1, y1), both ends included: a dab
 * on every pixel of the line, so fast mouse moves leave no gaps. */
void raster_line(struct target *t, enum tip tip, int32_t size, int32_t x0, int32_t y0,
                 int32_t x1, int32_t y1);
/* The points of the 1-pixel line (Bresenham), both ends included: calls
 * fn for each, in order. Returns how many. */
typedef void (*point_fn)(void *context, int32_t x, int32_t y);
int32_t raster_line_points(int32_t x0, int32_t y0, int32_t x1, int32_t y1, point_fn fn,
                           void *context);
/* The airbrush: `count` random dots within the circle (seed advances). */
void raster_spray(struct target *t, int32_t size, int32_t x, int32_t y, int32_t count,
                  uint32_t *seed);

/* Shapes. */
enum shape_kind {
    SHAPE_LINE, SHAPE_CURVE, SHAPE_RECT, SHAPE_ROUND_RECT, SHAPE_ELLIPSE, SHAPE_POLYGON,
    SHAPE_TRIANGLE, SHAPE_RIGHT_TRIANGLE, SHAPE_DIAMOND, SHAPE_HEXAGON, SHAPE_ARROW,
    SHAPE_STAR,
    SHAPE_COUNT
};
#define SHAPE_MAX_POINTS 256

struct fpoint { float x, y; };

/* The outline points of a box shape (triangle, arrow, star...) inside box
 * [x0, x1] x [y0, y1]; returns how many (max 12). Not for rectangles,
 * ellipses, lines and curves. */
int  shape_outline(enum shape_kind kind, float x0, float y0, float x1, float y1,
                   struct fpoint *out);
/* The rows of a polygon (even-odd rule, sampled at pixel centres): fn
 * gets each run [a, b] of row y, inside clip's rows. Up to 4096 points. */
typedef void (*span_fn)(void *context, int32_t a, int32_t b, int32_t y);
void polygon_spans(const struct fpoint *p, int count, struct gfx_rect clip, span_fn fn,
                   void *context);
/* A filled polygon (even-odd rule, sampled at pixel centres). */
void raster_polygon_fill(struct target *t, const struct fpoint *p, int count);
/* A closed outline of `width` pixels along the polygon. */
void raster_polygon_outline(struct target *t, const struct fpoint *p, int count, int32_t width,
                            bool closed);
/* Ellipse inside box r: filled, or an outline `width` thick inside r. */
void raster_ellipse_fill(struct target *t, struct gfx_rect r);
void raster_ellipse_outline(struct target *t, struct gfx_rect r, int32_t width);
/* Rectangle / rounded rectangle (corner radius) in r. */
void raster_rect_outline(struct target *t, struct gfx_rect r, int32_t width);
void raster_round_rect_fill(struct target *t, struct gfx_rect r, int32_t radius);
void raster_round_rect_outline(struct target *t, struct gfx_rect r, int32_t radius,
                               int32_t width);
/* A cubic Bezier curve through p[0] .. p[3] (p[1], p[2] pull it). */
void raster_curve(struct target *t, const struct fpoint p[4], int32_t width);

/*
 * The fill bucket: every pixel connected to (x, y) (left, right, up,
 * down) with exactly its colour gets t->color. A SCANLINE fill: it fills
 * whole runs of a row at once and remembers runs to visit on a small
 * stack; when that is full, rows are marked to be scanned again later,
 * so memory stays bounded (a bitmap of 1 bit per pixel, plus the fixed
 * stack) however twisted the area is. No recursion.
 * Returns the number of pixels filled, or a negative error (-ENOMEM).
 */
int64_t raster_flood_fill(struct target *t, int32_t x, int32_t y);
/* For the self-test: the stack size (spans) the fill uses. */
extern size_t flood_stack_limit;

/* ---------------------------------------- the selection (select.c) -- */

/*
 * A selection is a RECTANGLE of the picture plus an optional MASK (one
 * byte per pixel of the rectangle: selected or not) for free-form and
 * inverted selections.
 *
 * While it only marks an area it is a "marquee". When it is moved (or
 * pasted, rotated, resized...), its pixels are LIFTED into a floating
 * picture of their own; the area they came from is filled with colour 2
 * (not when Ctrl copies). The floating pixels are drawn on the picture
 * as a live preview - see history.h - until the selection is dropped,
 * which commits one undo step for the whole move.
 */
struct selection {
    bool               active;
    struct gfx_rect    rect;        /* where it is now, on the picture     */
    uint8_t           *mask;        /* NULL: all of rect; else per pixel of
                                       the FLOATING size (pixels' size)   */
    /* Floating. */
    bool               floating;
    struct gfx_surface pixels;      /* the lifted pixels (their own size)  */
    struct gfx_rect    hole;        /* where they came from (empty: copy)  */
    uint8_t           *hole_mask;   /* the mask the hole had               */
    uint32_t           hole_color;  /* what fills the hole (colour 2)      */
    bool               transparent; /* pixels of colour `key` don't show  */
    uint32_t           key;
};

void selection_free(struct selection *s);
/* A rectangle marquee (cut to the picture); false if empty. */
bool selection_set_rect(struct selection *s, const struct gfx_surface *img, struct gfx_rect r);
/* A free-form marquee from the lasso's points; false if nothing inside. */
bool selection_set_lasso(struct selection *s, const struct gfx_surface *img,
                         const struct fpoint *p, int count);
/* Everything not selected becomes selected (and the other way round). */
int  selection_invert(struct selection *s, const struct gfx_surface *img);
/* Is (x, y) of the picture inside the selection (mask included)? */
bool selection_contains(const struct selection *s, int32_t x, int32_t y);
/* Lift the selected pixels into a floating picture. With `leave_hole`
 * the area they came from will be filled with hole_color. Opens no
 * history step: the caller has one open (live). */
int  selection_lift(struct selection *s, const struct gfx_surface *img, bool leave_hole,
                    uint32_t hole_color);
/* Draw the hole and the floating pixels (scaled to s->rect) on target. */
void selection_draw(const struct selection *s, struct target *t);
/* Fill the selected area (marquee) with t->color. */
void selection_fill(const struct selection *s, struct target *t);
/* The selected pixels as a new picture of rect's size (outside the mask:
 * `outside`). */
int  selection_extract(const struct selection *s, const struct gfx_surface *img,
                       uint32_t outside, struct gfx_surface *out);
/* Replace the floating pixels (rotated, resized...) and the mask (of
 * next's size, malloc'd; NULL: all selected). Both are taken over. */
void selection_replace_pixels(struct selection *s, struct gfx_surface *next, uint8_t *mask);

/* ----------------------------------------------- colours (colors.c) -- */

struct hsv { float h, s, v; };          /* h 0-360, s and v 0-1            */

struct hsv color_to_hsv(uint32_t rgb);
uint32_t   color_from_hsv(struct hsv c);
/* "#1A2B3C"; out must hold 8 bytes. */
void       color_to_hex(uint32_t rgb, char out[8]);
/* Parse "#1a2b3c", "1A2B3C" or "#abc"; false if it isn't one. */
bool       color_from_hex(const char *text, uint32_t *rgb);

#define PALETTE_COUNT 20
#define CUSTOM_COUNT  10
extern const uint32_t palette[PALETTE_COUNT];

/* ----------------------------------------------- files (fileio.c) -- */

/*
 * Open a BMP file as a picture (opaque; transparency put on white).
 * On failure *out is untouched and `detail` says why in words.
 * *bits gets the file's bits per pixel, *file_size its size.
 */
int  picture_load(const char *path, struct gfx_surface *out, int *bits, uint64_t *file_size,
                  char *detail, size_t detail_size);
/* The same from a file opened for reading (the file chooser's, TK5d);
 * `name` is for the messages. The handle stays open. */
int  picture_load_handle(int handle, const char *name, struct gfx_surface *out, int *bits,
                         uint64_t *file_size, char *detail, size_t detail_size);
/* The picture as a BMP into an empty file opened for writing (the file
 * chooser's Save, which then puts it in place safely): 0 or an error. */
int  picture_write(int handle, const struct gfx_surface *img, int bits);
/*
 * Save a picture as a BMP (24-bit, or 32-bit if bits == 32) SAFELY: into
 * a temporary file next to it, synced to the disk, then the old file
 * aside, the new one in its place, the old one deleted, and a sync again
 * (so "saved" means on the disk) - if anything fails, what was done is
 * undone and the old file is never lost or half-written.
 */
int  picture_save(const struct gfx_surface *img, const char *path, int bits, char *detail,
                  size_t detail_size);
/* For the self-test: make save step N fail (1 = writing, 2 = the sync of
 * the new file, 3 = the replace; 0 = none). */
extern int paint_save_fail_step;
/* The format of the picture picture_load opened last (BMP, PNG, ...). */
extern enum gfx_image_format paint_last_format;
/* The size a BMP of this picture has. */
uint64_t picture_file_size(int32_t width, int32_t height, int bits);
/* A sentence for an error code ("The disk is full."). */
const char *paint_error_text(int error);
/* "/disk/a/b.bmp" -> "b.bmp". */
const char *path_base_name(const char *path);

/* The clipboard: a picture goes on it as a BMP file (CLIPBOARD_IMAGE),
 * which other programs can paste. 0 or a negative error (-EFBIG: too big
 * for the system clipboard). */
int  clipboard_put_picture(const struct gfx_surface *img);
/* A picture from the clipboard (opaque); -ENOENT if there is none. */
int  clipboard_get_picture(struct gfx_surface *out);

/* ------------------------------------------- self-test (selftest.c) -- */

/* argv[2] == "big": the speed test on a 4000 x 3000 picture. */
int  paint_selftest(int argc, char **argv);

/* ===================================================================== */
/*                          THE USER INTERFACE                           */
/* ===================================================================== */

/* Colours of Paint's own parts (the rest are the shared look's). */
#define COLOR_WORKSPACE     gfx_rgb(0x1B, 0x1B, 0x1D)   /* around the canvas */
#define COLOR_CANVAS_EDGE   gfx_rgba(0x00, 0x00, 0x00, 0x90)
#define COLOR_HANDLE        gfx_rgb(0xFF, 0xFF, 0xFF)
#define COLOR_HANDLE_EDGE   gfx_rgb(0x30, 0x30, 0x30)
#define COLOR_GRID          gfx_rgba(0x80, 0x80, 0x80, 0x70)
#define COLOR_ERROR         gfx_rgb(0xFF, 0x7B, 0x72)

struct fonts {
    const struct gfx_font *ui;          /* Sans 13                         */
    const struct gfx_font *small;       /* Sans 11: group labels           */
    const struct gfx_font *bold;
};
extern struct fonts fonts;

/* --------------------------------------------------------- the tools -- */

enum tool {
    TOOL_SELECT_RECT, TOOL_SELECT_FREE,
    TOOL_PENCIL, TOOL_FILL, TOOL_TEXT, TOOL_ERASER, TOOL_PICKER, TOOL_MAGNIFIER,
    TOOL_BRUSH, TOOL_SHAPE,
    TOOL_COUNT
};

enum brush {
    BRUSH_ROUND, BRUSH_CALLIGRAPHY_1, BRUSH_CALLIGRAPHY_2, BRUSH_AIRBRUSH, BRUSH_MARKER,
    BRUSH_COUNT
};

enum shape_style { STYLE_NONE, STYLE_SOLID };

/* Stroke widths offered by the Size menu. */
#define SIZE_COUNT 8
extern const int32_t size_choices[SIZE_COUNT];

/* Text: the fonts offered and the sizes (larger ones are scaled up). */
enum text_face { FACE_SANS, FACE_BOLD, FACE_MONO, FACE_COUNT };
#define TEXT_SIZE_COUNT 9
extern const int32_t text_sizes[TEXT_SIZE_COUNT];
#define TEXT_MAX 2048

/* A shape being drawn or adjusted. */
struct shape {
    bool          active;
    enum shape_kind kind;
    int           phase;            /* curve: 0 line, 1 and 2 the bends;
                                       polygon: 0 first edge, 1 adding   */
    struct fpoint p[SHAPE_MAX_POINTS];  /* line/curve/polygon points     */
    int           count;
    struct gfx_rect box;            /* box shapes: where it is            */
    bool          swapped;          /* drawn with the right button        */
    bool          adjustable;       /* finished: handles move/resize it   */
};

struct textbox {
    bool            active;
    struct gfx_rect box;            /* on the picture                     */
    char            text[TEXT_MAX];
    size_t          length, caret;
    bool            swapped;
};

/* What a drag on the workspace is doing. */
enum drag {
    DRAG_NONE,
    DRAG_STROKE,                    /* pencil, brush, eraser               */
    DRAG_MARQUEE,                   /* drawing a rectangle selection       */
    DRAG_LASSO,                     /* drawing a free-form selection       */
    DRAG_MOVE_SELECTION,
    DRAG_RESIZE_SELECTION,
    DRAG_SHAPE_NEW,                 /* the first drag of a shape           */
    DRAG_SHAPE_POINT,               /* a curve bend / polygon point / end  */
    DRAG_SHAPE_MOVE,
    DRAG_SHAPE_RESIZE,
    DRAG_TEXT_NEW,                  /* drawing the text box                */
    DRAG_TEXT_MOVE,
    DRAG_CANVAS,                    /* the canvas size handles             */
    DRAG_THUMB,                     /* a scroll bar's thumb                */
    DRAG_ZOOM_SLIDER,
    DRAG_PAN,                       /* middle button                       */
};

/* The 8 handles around a box: which one (or none). */
enum handle { H_NONE = -1, H_NW, H_N, H_NE, H_E, H_SE, H_S, H_SW, H_W };

/* --------------------------------------------- the view (view.c) -- */

#define MENU_BAR_H    LOOK_MENU_BAR_H
#define TOOLBAR_H     90
#define STATUS_H      28
#define CANVAS_PAD    10            /* workspace edge to the canvas        */
#define HANDLE_SIZE   7
#define SCROLLBAR     LOOK_SCROLLBAR_SIZE

/* Zoom is a number of EIGHTHS: 8 = 100%, 1 = 12.5%, 64 = 800%. */
#define ZOOM_MIN      1
#define ZOOM_MAX      64
#define ZOOM_ONE      8
#define ZOOM_GRID     32            /* 400%: the pixel grid can show       */

struct view {
    struct wm_window   *window;
    struct gfx_surface *surface;
    int32_t  width, height;
    bool     focused, visible;

    /* Areas, from view_layout(). */
    struct gfx_rect menu_bar, toolbar, workspace, status;
    struct look_scrollbar vbar, hbar;

    int32_t  zoom;                  /* eighths                             */
    int64_t  scroll_x, scroll_y;    /* window pixels scrolled              */

    /* What must be repainted before the next present. */
    struct gfx_rect damage[24];
    int      damage_count;
};

void view_layout(void);
void view_damage(struct gfx_rect r);
void view_damage_all(void);
/* Picture rectangle r changed: repaint where it shows (plus `grow`
 * window pixels around, for outlines and handles). */
void view_damage_canvas(struct gfx_rect r, int32_t grow);

/*
 * THE COORDINATE MAPS. The canvas's top-left shows at window pixel
 * (origin_x, origin_y); picture pixel x covers window pixels
 * [origin + x * zoom / 8, origin + (x + 1) * zoom / 8). Going back,
 * window pixel sx is picture pixel floor((sx - origin) * 8 / zoom).
 * Both directions use the same rounding, so a round trip of a picture
 * pixel always comes back to itself.
 */
int32_t view_origin_x(void);
int32_t view_origin_y(void);
/* Window -> picture (may be outside the picture: negative, too big). */
int32_t view_to_canvas_x(int32_t sx);
int32_t view_to_canvas_y(int32_t sy);
/* Window -> picture with fractions (for smooth shapes and the lasso). */
float   view_to_canvas_fx(int32_t sx);
float   view_to_canvas_fy(int32_t sy);
/* Picture -> window: the first window pixel of picture pixel x. */
int32_t view_from_canvas_x(int64_t x);
int32_t view_from_canvas_y(int64_t y);
/* A picture rectangle -> the window rectangle it covers. */
struct gfx_rect view_rect_from_canvas(struct gfx_rect r);
/* The pure maps, for the self-test (zoom, origin given). */
int32_t zoom_to_canvas(int32_t s, int32_t origin, int32_t zoom);
int32_t zoom_from_canvas(int64_t c, int32_t origin, int32_t zoom);

/* Scroll / zoom. view_zoom_at keeps picture point under window (sx, sy)
 * where it is. */
void view_scroll_to(int64_t x, int64_t y);
void view_zoom_at(int32_t zoom, int32_t sx, int32_t sy);
void view_zoom_step(int direction, int32_t sx, int32_t sy);
void view_zoom_fit(void);
/* The window pixels of the canvas: [x, y, w, h]. */
struct gfx_rect view_canvas_rect(void);
/* The canvas-size handles (right, bottom, corner). */
struct gfx_rect view_canvas_handle(int which);
/* Paint the workspace part inside clip (picture, overlays, scroll bars). */
void view_paint_workspace(struct gfx_surface *s, struct gfx_rect clip);
/* Full screen: just the picture. */
void view_paint_fullscreen(struct gfx_surface *s, struct gfx_rect clip);
/* Draw the picture rectangle `src` (window rect dst) - the core of the
 * zoomed rendering, also used by the self-test's speed check. */
void view_render_canvas(struct gfx_surface *dst, struct gfx_rect clip, int32_t origin_x,
                        int32_t origin_y, int32_t zoom, const struct gfx_surface *img);

/* ------------------------------------------------ the toolbar -- */

/* Draws the tool bar inside clip; hit testing and its clicks. */
void toolbar_layout(void);
void toolbar_paint(struct gfx_surface *s, struct gfx_rect clip);
/* Pointer over the tool bar (moves, clicks). True if it was ours. */
bool toolbar_pointer(const struct input_event *e);
/* The open drop-down of the tool bar, if any. */
bool toolbar_popup_open(void);
void toolbar_popup_paint(struct gfx_surface *s, struct gfx_rect clip);
bool toolbar_popup_pointer(const struct input_event *e);
void toolbar_popup_close(void);
/* A one-line description of what is under the pointer, for the status. */
const char *toolbar_hint(void);
/* Repaint the tool bar (a tool or colour changed). */
void toolbar_damage(void);
/* Draw a small icon of a tool / shape in box r (also for menus). */
void icon_shape(struct gfx_surface *s, struct gfx_rect r, enum shape_kind k, uint32_t color);

/* ------------------------------------- menus and status (chrome.c) -- */

enum command {
    CMD_NONE,
    CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_SAVE_AS, CMD_PROPERTIES, CMD_EXIT,
    CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_DELETE, CMD_SELECT_ALL,
    CMD_INVERT_SELECTION, CMD_TRANSPARENT,
    CMD_ZOOM_IN, CMD_ZOOM_OUT, CMD_ZOOM_100, CMD_ZOOM_FIT, CMD_GRID, CMD_STATUS_BAR,
    CMD_FULL_SCREEN,
    CMD_CROP, CMD_RESIZE, CMD_ROTATE_RIGHT, CMD_ROTATE_LEFT, CMD_ROTATE_180,
    CMD_FLIP_VERTICAL, CMD_FLIP_HORIZONTAL, CMD_EDIT_COLORS, CMD_SWAP_COLORS,
    CMD_SELECT_RECT_TOOL, CMD_SELECT_FREE_TOOL,
    CMD_RECENT_FIRST,
    CMD_RECENT_LAST = CMD_RECENT_FIRST + 3,
    CMD_COUNT
};
#define RECENT_MAX 4

#define MENU_COUNT 4
void menu_bar_paint(struct gfx_surface *s, struct gfx_rect clip);
void menu_popup_paint(struct gfx_surface *s, struct gfx_rect clip);
void menu_open(int menu, bool select_first);
void menu_close(void);
int  menu_title_at(int32_t x, int32_t y);
enum command menu_key(const struct input_event *e);
enum command menu_pointer(const struct input_event *e, bool *consumed);
void menu_set_recent(const char *const *paths, size_t count);
bool command_enabled(enum command c);
bool command_checked(enum command c);

void status_paint(struct gfx_surface *s, struct gfx_rect clip);
/* The zoom controls in the status bar: [-] slider [+] and the label. */
struct gfx_rect status_zoom_slider(void);
struct gfx_rect status_zoom_button(int which);   /* 0 = minus, 1 = plus */
/* The zoom slider: its position <-> zoom. */
uint32_t zoom_to_permille(int32_t zoom);
int32_t  zoom_from_permille(uint32_t permille);

/* ------------------------------------------------ dialogs (dialogs.c) -- */

enum dialog_icon { ICON_INFO, ICON_WARNING, ICON_ERROR, ICON_QUESTION };

/* A one-line text field (the editing; the shared look draws it). */
#define FIELD_MAX FILE_PATH_MAX
struct text_field {
    char   text[FIELD_MAX];
    size_t length, cursor, anchor;
};
void field_set(struct text_field *f, const char *text);
bool field_key(struct text_field *f, const struct input_event *e);

/* What the open dialog is for (main.c acts on the answer). */
enum purpose {
    PURPOSE_NONE, PURPOSE_NOTICE, PURPOSE_ASK_SAVE, PURPOSE_OPEN, PURPOSE_SAVE_AS,
    PURPOSE_REPLACE, PURPOSE_PROPERTIES, PURPOSE_RESIZE, PURPOSE_COLORS,
};

void dialog_message(enum purpose purpose, enum dialog_icon icon, const char *title,
                    const char *text, const char *const *buttons, int count, int focus,
                    int cancel);
void dialog_prompt(enum purpose purpose, const char *title, const char *text,
                   const char *value);
void dialog_properties(void);
void dialog_resize(void);
/* Edit colours: for colour 1 (which = 0) or 2. */
void dialog_colors(int which);
void dialog_close(void);
bool dialog_open(void);
enum purpose dialog_purpose(void);
void dialog_layout(void);
void dialog_paint(struct gfx_surface *s, struct gfx_rect clip);
/* Input for the dialog: the button chosen (0, 1, 2...), or -1. */
int  dialog_key(const struct input_event *e);
int  dialog_pointer(const struct input_event *e);
/* The prompt's text; the forms' values (after OK). */
const char *dialog_text(void);
void dialog_set_error(const char *error);
bool dialog_properties_values(int32_t *width, int32_t *height);
bool dialog_resize_values(int32_t *width, int32_t *height, int32_t *skew_h, int32_t *skew_v,
                          char *error, size_t error_size);
uint32_t dialog_colors_value(void);
bool dialog_colors_add_custom(void);
int  dialog_colors_which(void);

/* ---------------------------------------------- the application -- */

struct app {
    /* The picture. */
    struct gfx_surface img;
    struct history     hist;
    char               path[FILE_PATH_MAX];  /* "" = Untitled             */
    int                bits;                 /* 24 or 32: how it is saved */
    uint64_t           file_size;            /* on disk; 0 = not saved    */

    /* Tools. */
    enum tool          tool, previous_tool;  /* picker/magnifier go back  */
    enum brush         brush;
    enum shape_kind    shape_kind;
    enum shape_style   outline, fill;
    int32_t            size;                 /* stroke width              */
    uint32_t           color[2];             /* colour 1, colour 2        */
    uint32_t           custom[CUSTOM_COUNT];
    int                custom_count;
    enum text_face     face;
    int32_t            text_size;
    bool               text_opaque;
    bool               transparent_selection;

    /* What is going on. */
    struct selection   sel;
    struct shape       shape;
    struct textbox     text;
    enum drag          drag;
    int                drag_button;          /* 0 left, 1 right            */
    enum handle        drag_handle;
    int32_t            drag_x, drag_y;       /* window, where it started   */
    float              drag_fx, drag_fy;     /* picture, where it started  */
    struct gfx_rect    drag_rect;            /* the box when it started    */
    int32_t            last_cx, last_cy;     /* stroke: the last point     */
    int32_t            canvas_w, canvas_h;   /* DRAG_CANVAS: the new size  */
    int                canvas_handle;
    struct fpoint     *lasso;                /* DRAG_LASSO points          */
    int                lasso_count, lasso_capacity;
    uint32_t           spray_seed;
    uint64_t           next_spray;

    /* Pointer. */
    int32_t            mouse_x, mouse_y;
    bool               mouse_in_canvas;
    uint64_t           last_click_ms;
    int32_t            last_click_x, last_click_y;

    /* View options. */
    struct view        view;
    bool               grid, status_bar, full_screen;

    /* Menus, dialogs, messages. */
    int                menu_open, menu_hover, menu_bar_hover;
    char               status[200];
    bool               status_is_error;
};
extern struct app app;

/* main.c: is there a picture to paste (ours, or the clipboard's)? */
bool paste_available(void);
/* main.c: run a command (menus, keys, tool bar). */
void command_run(enum command c);
/* Show a passing message (or error) in the status bar. */
void status_message(bool error, const char *format, ...) PRINTF_FORMAT(2, 3);
/* main.c: an error the user must see (a dialog). */
void notice(enum dialog_icon icon, const char *title, const char *text);

/* tools.c */
void tool_select(enum tool t);
/* Finish whatever is in progress (shape, text, floating selection). */
void tools_commit(void);
/* Cancel it (Esc). True if there was something. */
bool tools_cancel(void);
void tools_pointer(const struct input_event *e);
bool tools_key(const struct input_event *e);
void tools_tick(void);
uint64_t tools_next_tick(void);
/* Redraw the live shape / text (style, colour or size changed). */
void tools_refresh_live(void);
/* Paint the overlays of the tools (handles, outlines) inside clip. */
void tools_paint_overlay(struct gfx_surface *s, struct gfx_rect clip);
/* The picture changed size or was replaced: drop what refers to it. */
void tools_reset(void);
/* "Rectangle", "Star"... */
const char *shape_name(enum shape_kind k);
/* Make a floating selection of `pixels` at the visible top-left. */
void tools_paste(struct gfx_surface *pixels);
/* Selection commands. */
void tools_select_all(void);
void tools_invert_selection(void);
void tools_delete_selection(void);
bool tools_has_selection(void);
/* Lift (if needed) and transform the selection's pixels. */
int  tools_transform_selection(int (*fn)(const struct gfx_surface *, void *,
                                         struct gfx_surface *), void *context);
/* The selection's pixels (for copy/crop). */
int  tools_selection_picture(struct gfx_surface *out);
struct gfx_rect tools_selection_rect(void);

#endif
