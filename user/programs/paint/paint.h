/*
 * paint.h - the pieces of Paint, the Kovalen picture editor, and how they
 * fit together.
 *
 * Paint is a simple bitmap editor in the spirit of the classic desktop
 * paint programs: one picture, a tool bar of drawing tools, two colours
 * (colour 1 draws, colour 2 erases and fills shapes), undo, and BMP files.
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
 *   THE USER INTERFACE (Kovalen UI, kui: TOOLKIT.md; moved in TK7)
 *     ui.c        what the window shows, described each frame: the menu
 *                 bar, the ribbon (tools, shapes, colours), the canvas
 *                 (one custom element), the status bar and the dialogs.
 *     icons.c     the ribbon's pictograms, drawn for the scale and theme.
 *     view.c      the canvas element: zoom, scrolling, coordinate maps
 *                 between the element and the picture, drawing the
 *                 visible part.
 *     tools.c     what the pointer does with each tool: strokes, shapes
 *                 that stay adjustable, the text box, picking, zooming.
 *     main.c      the program: arguments, settings, the update (commands,
 *                 keys, the file chooser, the dialogs' answers, agents),
 *                 and the self-test's scenes.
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
#include "kui/kui.h"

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
    /* Counts every change of the picture the history saw (a step put on
     * the list, an undo, a redo, the list cleared): equal numbers at two
     * moments mean nothing was changed in between (main.c: the chooser). */
    uint64_t     edits;
    /* The picture the open step is for (history_begin's; history_commit
     * compares the saved tiles with it: L7). */
    const struct gfx_surface *picture;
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
/* Would a new step holding `step_bytes` fit in the history without
 * dropping any undo step there is now (the redo steps go, as for any new
 * change)? Asked before an AGENT's change (M2): an agent may not make the
 * person's earlier changes impossible to undo. */
bool history_keeps_undo(const struct history *h, size_t step_bytes);
/* The most the open step can grow when rectangle r of img is drawn on:
 * the tiles of r (cut to the picture) it has not saved yet. */
size_t history_rect_bytes(const struct history *h, const struct gfx_surface *img,
                          struct gfx_rect r);
/* An agent's change refused by history_keeps_undo (Paint's own code). */
#define PAINT_UNDO_FULL (-EDQUOT)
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
/* A live preview's redraw of a floating selection moved or changed: put
 * back what the last preview drew (t->hist, live and open), then draw. */
void selection_redraw(const struct selection *s, struct target *t);
/* Fill the selected area (marquee) with t->color. */
void selection_fill(const struct selection *s, struct target *t);
/* The selected pixels as a new picture of rect's size (outside the mask:
 * `outside`). */
int  selection_extract(const struct selection *s, const struct gfx_surface *img,
                       uint32_t outside, struct gfx_surface *out);
/* Replace the floating pixels (rotated, resized...) and the mask (of
 * next's size, malloc'd; NULL: all selected). Both are taken over. */
void selection_replace_pixels(struct selection *s, struct gfx_surface *next, uint8_t *mask);
/* Put lifted pixels back as a marquee again (only before anything of
 * them was drawn: the picture was never changed). */
void selection_unlift(struct selection *s);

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
 * Open a picture file (BMP, PNG, JPEG, GIF) as a picture (opaque;
 * transparency put on white). On failure *out is untouched and `detail`
 * says why in words. *bits gets a BMP's own bits per pixel (1-32; other
 * formats 24, or 32 with transparency), *file_size the file's size.
 */
int  picture_load(const char *path, struct gfx_surface *out, int *bits, uint64_t *file_size,
                  char *detail, size_t detail_size);
/* The same from a file opened for reading (the file chooser's, TK5d);
 * `name` is for the messages. The handle stays open. */
int  picture_load_handle(int handle, const char *name, struct gfx_surface *out, int *bits,
                         uint64_t *file_size, char *detail, size_t detail_size);
/* The formats Paint saves, by the file name's extension (any case):
 * .bmp, .png; anything else is PICTURE_UNSAVED (JPEG and GIF: Kovalen has
 * no encoder for them). */
enum picture_format { PICTURE_UNSAVED, PICTURE_BMP, PICTURE_PNG };
enum picture_format picture_format_of(const char *path);
/* What the person is told when a name's format can't be saved. */
#define PAINT_SAVE_FORMATS "Paint saves BMP and PNG pictures (.bmp, .png). It can't save " \
                           "JPEG or GIF: Kovalen has no JPEG or GIF encoder."
/* The picture in `format` (BMP: 24-bit, or 32 if bits == 32) into an
 * empty file opened for writing (the file chooser's Save, which then puts
 * it in place safely): 0 or an error (-EINVAL for PICTURE_UNSAVED,
 * -ENOMEM if the PNG can't be made). *written (may be NULL) gets the
 * file's size. */
int  picture_write(int handle, const struct gfx_surface *img, enum picture_format format,
                   int bits, uint64_t *written);
/*
 * Save a picture SAFELY as the format its name says (BMP 24-bit, or
 * 32-bit if bits == 32; PNG): into a temporary file next to it, synced
 * to the disk, then the old file aside, the new one in its place, the old
 * one deleted, and a sync again (so "saved" means on the disk) - if
 * anything fails, what was done is undone and the old file is never lost
 * or half-written. A name Paint can't save (picture_format_of) is -EINVAL
 * before anything is written. *written (may be NULL) gets the file's
 * size.
 */
int  picture_save(const struct gfx_surface *img, const char *path, int bits, uint64_t *written,
                  char *detail, size_t detail_size);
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
    bool          swapped;          /* drawn in colour 2                  */
    bool          adjustable;       /* finished: handles move/resize it   */
};

struct textbox {
    bool            active;
    struct gfx_rect box;            /* on the picture                     */
    char            text[TEXT_MAX];
    size_t          length, caret;
    bool            swapped;
};

/* What a drag on the canvas is doing. */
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
    DRAG_PAN,                       /* Space held: the picture follows     */
};

/* The 8 handles around a box: which one (or none). */
enum handle { H_NONE = -1, H_NW, H_N, H_NE, H_E, H_SE, H_S, H_SW, H_W };

/* --------------------------------------------- the view (view.c) -- */

/*
 * The canvas element (ui.c) is a kui custom element; everything in this
 * section is in ITS pixels, from its top-left: the workspace is the
 * element less the scroll bars, and the pointer's positions are the
 * element's (kui's KUI_TRACK messages give them so).
 */
#define CANVAS_PAD    10            /* workspace edge to the canvas        */
#define HANDLE_SIZE   7
/* kui's room for a scroll bar (1.4), in the canvas's pixels. */
#define SCROLLBAR     kui_scaled(KUI_SCROLLBAR_ROOM, app.scale > 0 ? app.scale : 100)

/* Zoom is a number of EIGHTHS: 8 = 100%, 1 = 12.5%, 64 = 800%. */
#define ZOOM_MIN      1
#define ZOOM_MAX      64
#define ZOOM_ONE      8
#define ZOOM_GRID     32            /* 400%: the pixel grid can show       */

/* The colours the workspace is drawn in: from the theme (view_colors). */
struct view_colors {
    uint32_t ground;                /* around the canvas                   */
    uint32_t edge;                  /* the canvas's shadow line            */
    uint32_t ink;                   /* dotted outlines                     */
    uint32_t grid;
};

struct view {
    int32_t  width, height;         /* the canvas element, pixels          */
    struct gfx_rect workspace;      /* from view_layout()                  */
    struct kui_scrollbar vbar, hbar;  /* kui's bars (1.4), drawn by kui      */
    const struct kui_theme *bar_theme;  /* while painting: the canvas's theme */
    struct view_colors colors;

    int32_t  zoom;                  /* eighths                             */
    int64_t  scroll_x, scroll_y;    /* pixels scrolled                     */

    /* What must be repainted (the element's changed parts). */
    struct gfx_rect damage[24];
    int      damage_count;
};

void view_layout(void);
void view_damage(struct gfx_rect r);
void view_damage_all(void);
/* Picture rectangle r changed: repaint where it shows (plus `grow`
 * pixels around, for outlines and handles). */
void view_damage_canvas(struct gfx_rect r, int32_t grow);
/* The workspace's colours for this theme (dark: today's look). */
void view_colors(struct view_colors *c, const struct kui_theme *theme, bool dark);

/*
 * THE COORDINATE MAPS. The canvas's top-left shows at element pixel
 * (origin_x, origin_y); picture pixel x covers element pixels
 * [origin + x * zoom / 8, origin + (x + 1) * zoom / 8). Going back,
 * element pixel sx is picture pixel floor((sx - origin) * 8 / zoom).
 * Both directions use the same rounding, so a round trip of a picture
 * pixel always comes back to itself.
 */
int32_t view_origin_x(void);
int32_t view_origin_y(void);
/* Element -> picture (may be outside the picture: negative, too big). */
int32_t view_to_canvas_x(int32_t sx);
int32_t view_to_canvas_y(int32_t sy);
/* Element -> picture with fractions (for smooth shapes and the lasso). */
float   view_to_canvas_fx(int32_t sx);
float   view_to_canvas_fy(int32_t sy);
/* Picture -> element: the first pixel of picture pixel x. */
int32_t view_from_canvas_x(int64_t x);
int32_t view_from_canvas_y(int64_t y);
/* A picture rectangle -> the element rectangle it covers. */
struct gfx_rect view_rect_from_canvas(struct gfx_rect r);
/* The pure maps, for the self-test (zoom, origin given). */
int32_t zoom_to_canvas(int32_t s, int32_t origin, int32_t zoom);
int32_t zoom_from_canvas(int64_t c, int32_t origin, int32_t zoom);

/* Scroll / zoom. view_zoom_at keeps picture point under element pixel
 * (sx, sy) where it is. */
void view_scroll_to(int64_t x, int64_t y);
void view_zoom_at(int32_t zoom, int32_t sx, int32_t sy);
void view_zoom_step(int direction, int32_t sx, int32_t sy);
void view_zoom_fit(void);
/* The pixels of the canvas: [x, y, w, h]. */
struct gfx_rect view_canvas_rect(void);
/* The canvas-size handles (right, bottom, corner). */
struct gfx_rect view_canvas_handle(int which);
/* Paint the workspace part inside clip (picture, overlays, scroll bars)
 * into s, whose pixel (0, 0) is the element's top-left. */
void view_paint_workspace(struct gfx_surface *s, struct gfx_rect clip);
/* Full screen: just the picture, centred on black. */
void view_paint_fullscreen(struct gfx_surface *s, struct gfx_rect clip);
/* A handle: a small white square with a dark edge. */
void view_handle_paint(struct gfx_surface *s, struct gfx_rect r);
/* Draw the picture rectangle `src` (element rect dst) - the core of the
 * zoomed rendering, also used by the self-test's speed check. */
void view_render_canvas(struct gfx_surface *dst, struct gfx_rect clip, int32_t origin_x,
                        int32_t origin_y, int32_t zoom, const struct gfx_surface *img);
/* The zoom slider's scale: its position (0-1000) <-> zoom. */
uint32_t zoom_to_permille(int32_t zoom);
int32_t  zoom_from_permille(uint32_t permille);
/* "100%", "12.5%". */
void zoom_text(int32_t zoom, char *out, size_t size);

/* ------------------------------------------------- the icons (icons.c) -- */

enum icon {
    IC_NONE, IC_PASTE, IC_CUT, IC_COPY, IC_SELECT, IC_SELECT_FREE, IC_CROP, IC_RESIZE,
    IC_ROTATE, IC_PENCIL, IC_FILL, IC_TEXT, IC_ERASER, IC_PICKER, IC_MAGNIFIER, IC_BRUSH,
    IC_CALLI_1, IC_CALLI_2, IC_AIRBRUSH, IC_MARKER, IC_SIZE, IC_WHEEL, IC_SHAPES,
    IC_SHAPE_FIRST,                     /* + shape kind */
    IC_COUNT = IC_SHAPE_FIRST + SHAPE_COUNT
};

/* Paint's pictograms, drawn with the gfx library's smooth lines (no image
 * files), as kui images: made again for a new scale or theme (icons_make
 * says whether anything changed). `ink` the text colour, `off` the
 * disabled one. -ENOMEM leaves the old ones. */
int  icons_make(uint32_t scale, bool dark, uint32_t ink, uint32_t off, uint32_t accent);
/* An icon (enabled or not); NULL before icons_make. */
const struct gfx_surface *icon_image(enum icon icon, bool enabled);
/* Changes when the icons were made again (kui's image_version). */
uint64_t icons_version(void);
void icons_free(void);

/* --------------------------------------------- commands, messages -- */

enum command {
    CMD_NONE,
    CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_SAVE_AS, CMD_PROPERTIES, CMD_EXIT,
    CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_PASTE_FROM, CMD_DELETE,
    CMD_SELECT_ALL, CMD_INVERT_SELECTION, CMD_TRANSPARENT,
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
#define MENU_COUNT 4                    /* File, Edit, View, Image          */

/* The ribbon's drop-down menus (anchored under their buttons). */
enum dropdown {
    DROP_NONE = -1,
    DROP_SELECT, DROP_ROTATE, DROP_OUTLINE, DROP_FILL, DROP_SIZE, DROP_TEXT_SIZE,
    /* a folded group's choices (a narrow window) */
    DROP_GROUP_CLIPBOARD, DROP_GROUP_IMAGE, DROP_GROUP_TOOLS, DROP_GROUP_BRUSHES,
    DROP_GROUP_SHAPES, DROP_GROUP_COLORS,
    DROP_COUNT
};

/* What update hears (kui_msg.msg). */
enum msg {
    MSG_NONE,
    MSG_CLOSE, MSG_KEYS, MSG_CHOICES, MSG_SHOWN,
    MSG_CANVAS,                         /* the canvas element: pointer, keys, size */
    MSG_MENU_TITLE, MSG_MENU_CLOSE, MSG_COMMAND,
    MSG_DROPDOWN,                       /* a ribbon button with a menu: .value which */
    MSG_TOOL, MSG_BRUSH, MSG_SHAPE,     /* .value: the tool, brush, shape     */
    MSG_SIZE, MSG_OUTLINE, MSG_FILL, MSG_FACE, MSG_TEXT_SIZE, MSG_TEXT_OPAQUE,
    MSG_SLOT,                           /* colour 1 or 2 chosen (.value 0, 1)  */
    MSG_SWATCH,                         /* .value: palette 0-19, custom 20-29  */
    MSG_ZOOM_SLIDER, MSG_ZOOM_OUT, MSG_ZOOM_IN,
    MSG_DIALOG, MSG_DIALOG_BUTTON, MSG_DIALOG_FIELD, MSG_DIALOG_OPTION,
    MSG_DIALOG_SWATCH, MSG_COLOR_SQUARE, MSG_HUE_BAR, MSG_ADD_CUSTOM,
    MSG_CHOOSER, MSG_DROP, MSG_TICK, MSG_FOCUS,
};

/* -------------------------------------------------------- dialogs -- */

enum dialog_icon { ICON_INFO, ICON_WARNING, ICON_ERROR, ICON_QUESTION };

enum dialog_kind {
    DIALOG_NONE,
    DIALOG_MESSAGE,                     /* a sign, a text, buttons           */
    DIALOG_PROMPT,                      /* a text, a field (no file chooser) */
    DIALOG_PROPERTIES, DIALOG_RESIZE, DIALOG_COLORS,
};

/* What the open dialog is for (main.c acts on the answer). */
enum purpose {
    PURPOSE_NONE, PURPOSE_NOTICE, PURPOSE_ASK_SAVE, PURPOSE_OPEN, PURPOSE_SAVE_AS,
    PURPOSE_REPLACE, PURPOSE_PROPERTIES, PURPOSE_RESIZE, PURPOSE_COLORS,
    PURPOSE_PASTE_FROM,
};

/* The forms' fields (each a kui field; its text kept here). */
enum form_field {
    FF_WIDTH, FF_HEIGHT,                            /* properties             */
    FF_HORIZONTAL, FF_VERTICAL, FF_SKEW_H, FF_SKEW_V, /* resize and skew       */
    FF_HUE, FF_SAT, FF_VAL, FF_RED, FF_GREEN, FF_BLUE, FF_HEX, /* edit colours */
    FF_COUNT
};
/* The forms' check boxes and radios (MSG_DIALOG_OPTION's .value). */
enum form_option { OPT_PERCENT, OPT_PIXELS, OPT_KEEP_RATIO };

#define FIELD_MAX FILE_PATH_MAX
#define FORM_FIELD_MAX 16

struct dialog {
    enum dialog_kind kind;
    enum purpose     purpose;
    uint64_t         generation;        /* in its ids: a message for an older
                                           dialog can't answer this one      */
    enum dialog_icon icon;
    char             title[64];
    char             text[400];
    char             error[200];
    const char      *buttons[3];
    int              button_count, focus, cancel;
    bool             person_only;       /* agents can't answer it            */
    char             field[FIELD_MAX];  /* DIALOG_PROMPT                     */
    char             form[FF_COUNT][FORM_FIELD_MAX];
    /* resize and skew */
    bool             percent, keep_ratio;
    int32_t          base_w, base_h;
    /* edit colours */
    int              which;             /* colour 1 (0) or 2                 */
    uint32_t         rgb, original;
    struct hsv       hsv;
    bool             custom_changed;
};

/* --------------------------------------------- the application -- */

/* Who gets the keys next (apply_focus in main.c). */
enum focus_want { FOCUS_NONE, FOCUS_CANVAS, FOCUS_DIALOG };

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
    int                active_color;         /* the slot the palette sets */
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
    int                drag_button;          /* 0 colour 1, 1 colour 2     */
    enum handle        drag_handle;
    int32_t            drag_x, drag_y;       /* element, where it started  */
    float              drag_fx, drag_fy;     /* picture, where it started  */
    struct gfx_rect    drag_rect;            /* the box when it started    */
    int32_t            last_cx, last_cy;     /* stroke: the last point     */
    int32_t            canvas_w, canvas_h;   /* DRAG_CANVAS: the new size  */
    int                canvas_handle;
    struct fpoint     *lasso;                /* DRAG_LASSO points          */
    int                lasso_count, lasso_capacity;
    uint32_t           spray_seed;
    uint64_t           next_spray;

    /* Pointer (element pixels). */
    int32_t            mouse_x, mouse_y;
    bool               mouse_in_canvas;
    uint64_t           last_click_ms;
    int32_t            last_click_x, last_click_y;
    bool               space_held;           /* Space down: drags pan      */

    /* View options. */
    struct view        view;
    bool               grid, status_bar, full_screen;

    /* The window (ui.c describes it from these). */
    kui_app           *kui;
    uint32_t           scale;                /* percent                    */
    bool               dark;                 /* the theme's                */
    bool               window_active;
    int                menu_open;            /* -1 none, else 0..3         */
    uint64_t           menu_generation;
    enum dropdown      dropdown;             /* the ribbon's open menu     */
    bool               context_open;         /* the canvas's right-click menu */
    int32_t            context_x, context_y; /* where (window pixels)      */
    struct dialog      dialog;
    enum focus_want    want_focus;
    int                focus_tries;
    char               status[200];
    bool               status_is_error;
    uint64_t           now_ms;               /* the clock (a scene's own)  */

    /* The self-test's scenes: no settings, files or clipboard of the
     * person's; a clock that moves only when told. */
    bool               scene;
    bool               scene_chooser;        /* a scene: answer as if a chooser */
    int                scene_chooser_error;  /* ...or refuse to show it (< 0)  */
    uint32_t           scene_requests;
    char               scene_log[256];
};
extern struct app app;

/* main.c */
uint64_t app_clock(void);
/* Has the canvas the keys (the text tool's caret shows)? */
bool app_canvas_has_keys(void);
bool paste_available(void);
/* Run a command (menus, keys, the ribbon, agents). */
void command_run(enum command c);
bool command_enabled(enum command c);
bool command_checked(enum command c);
bool command_person_only(enum command c);
/* The sentence for a failed clipboard read or write (main.c; L3). */
void clipboard_problem_text(int err, const char *what, char *out, size_t size);
/* The recent files (for the File menu). */
size_t app_recent(const char *const **paths);
/* Show a passing message (or error) in the status bar. */
void status_message(bool error, const char *format, ...) PRINTF_FORMAT(2, 3);
/* An error the person must see (a dialog). */
void notice(enum dialog_icon icon, const char *title, const char *text);
void paint_update(kui_app *a, void *state, const struct kui_msg *m, void *user);
struct kui_app_def paint_app_def(int32_t width, int32_t height);

/* ui.c */
void paint_view(kui_ui *ui, const void *state, void *user);
int  ui_setup(kui_ui *ui);
/* Ids of what the self-test and main.c reach (the last frame's). */
kui_id ui_canvas_id(void);
kui_id ui_menu_title_id(int menu);
kui_id ui_menu_item_id(enum command c);
kui_id ui_context_item_id(enum command c);
kui_id ui_dropdown_button_id(enum dropdown d);
kui_id ui_dropdown_item_id(enum dropdown d, int index);
kui_id ui_tool_id(enum tool t);
kui_id ui_swatch_id(int index);
kui_id ui_menu_swatch_id(int index);
kui_id ui_slot_id(int which);
kui_id ui_zoom_slider_id(void);
kui_id ui_dialog_id(void);
kui_id ui_dialog_button_id(int index);
kui_id ui_dialog_field_id(void);
kui_id ui_form_field_id(enum form_field f);
kui_id ui_form_option_id(enum form_option o);
kui_id ui_color_square_id(void);
kui_id ui_hue_bar_id(void);
/* The choice a ribbon message names (its segment's, by id), else .value. */
int ui_choice(uint32_t msg, kui_id element, int32_t value);
/* "N  path" for the File menu (a long path keeps its end). */
#define RECENT_LABEL_MAX 72
void recent_label(char *out, size_t size, size_t number, const char *path);
/* A dialog's sizes check: an error for the person, or true. */
bool check_size(int64_t w, int64_t h, char *error, size_t size);
/* A whole number from a form field ("  12 ", "-5"); false if it isn't. */
bool parse_number(const char *text, int64_t *out);

/* tools.c */
void tool_select(enum tool t);
/* Finish whatever is in progress (shape, text, floating selection). */
void tools_commit(void);
/* Cancel it (Esc). True if there was something. */
bool tools_cancel(void);
/* The canvas's pointer: element pixels, `button` 0 (colour 1) or 1
 * (colour 2), `modifiers` MOD_* (abi/input.h). */
enum pointer_what { POINTER_MOVE, POINTER_DOWN, POINTER_DRAG, POINTER_UP };
void tools_pointer(enum pointer_what what, int32_t x, int32_t y, int button,
                   uint32_t modifiers);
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
const char *tool_name(enum tool t);
const char *brush_name(enum brush b);
/* Make a floating selection of `pixels` at the visible top-left. */
void tools_paste(struct gfx_surface *pixels);
/* Selection commands. */
void tools_select_all(void);
void tools_invert_selection(void);
void tools_delete_selection(void);
bool tools_has_selection(void);
/* Lift (if needed) and transform the selection's pixels with fn(context);
 * a free-form selection's mask (white = selected, black = not) goes
 * through fn(mask_context) - NULL: the same context - so a fill the
 * transform adds (the skew's corners) can be "not selected" (M6).
 * keep_undo (an agent's change): PAINT_UNDO_FULL, nothing changed, if
 * the step would push an older undo step out (history_keeps_undo). */
int  tools_transform_selection(int (*fn)(const struct gfx_surface *, void *,
                                         struct gfx_surface *), void *context,
                               void *mask_context, bool keep_undo);
/* The selection's pixels (for copy/crop). */
int  tools_selection_picture(struct gfx_surface *out);
struct gfx_rect tools_selection_rect(void);

/* The self-test's scenes (main.c): Paint headless, for the golden
 * pictures and the window's tests. */
enum paint_scene {
    PAINT_SCENE_MAIN, PAINT_SCENE_MAIN_LIGHT, PAINT_SCENE_MENU, PAINT_SCENE_TEXT_TOOL,
    PAINT_SCENE_RESIZE, PAINT_SCENE_PROPERTIES, PAINT_SCENE_COLORS, PAINT_SCENE_SAVE,
    PAINT_SCENE_SAVE_LIGHT, PAINT_SCENE_NARROW,
    PAINT_SCENE_COUNT
};
#define WINDOW_W_DEFAULT 1200
#define WINDOW_H_DEFAULT 700
int  paint_scene_open(kui_app **out, bool dark);
void paint_scene_step(kui_app *a, uint64_t now);
void paint_scene_poke(kui_app *a);
void paint_scene_close(kui_app *a);
void paint_scene_size(int32_t width, int32_t height);
int  paint_scene(enum paint_scene which, struct gfx_surface *out);
/* The scenes' picture: a blue disc, a red frame and a green line. */
void paint_scene_picture(void);

#endif
