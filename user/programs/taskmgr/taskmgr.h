/*
 * taskmgr.h - the Task Manager: what its parts share.
 *
 * The Task Manager shows the running programs (Processes page) and how
 * busy the processors and the memory are (Performance page), and can end
 * a program. It is split so that the arithmetic can be tested without a
 * screen:
 *
 *   model.c        pure computation: ring buffers, counter deltas and
 *                  percentages, sorting and filtering the process table,
 *                  number formatting. No system calls, no drawing - so
 *                  `taskmgr --selftest` (selftest.c) can feed it made-up
 *                  samples and check every answer.
 *   sample.c       the once-a-second sample: asks the kernel
 *                  (SYS_PROCESS_LIST, SYS_CPU_STATS, SYS_SYSTEM_INFO) and
 *                  turns the answers into the model's tables and histories.
 *   ui.c           drawing pieces: colours, fonts, icons, buttons, graphs.
 *   processes.c    the Processes page: the table, its columns, selection,
 *                  scrolling, sorting, the search filter.
 *   performance.c  the Performance page: CPU and Memory graphs and numbers.
 *   main.c         the window, the layout, the navigation rail, the "End
 *                  task" confirmation, and the event loop.
 *
 * HOW "CPU %" IS MEASURED
 * The kernel only counts: for each processor, timer ticks since it started
 * and how many of them its idle thread got; for each program, the CPU time
 * it has used. Those numbers only grow. A task manager samples them once a
 * second and divides the DIFFERENCES - "of the 1000 ticks of the last
 * second, 250 were idle: 75% busy". That is how every real task manager
 * works, and why the first second shows nothing yet.
 *
 * MEMORY
 * Everything is in static arrays sized by the kernel's own limits
 * (PROCESS_LIST_MAX programs, CPU_STATS_MAX processors), so after the
 * window is open nothing can run out of memory: no malloc at all.
 */
#ifndef TASKMGR_H
#define TASKMGR_H

#include "learnos.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "settings.h"

/* ------------------------------------------------------------- model.c -- */

#define SAMPLE_INTERVAL_MS 1000     /* how often everything is measured     */
#define HISTORY_LENGTH     60       /* samples kept: one minute of graph    */
#define PERMILLE_MAX       1000     /* percentages are kept in tenths       */

/*
 * A ring buffer of the last HISTORY_LENGTH values (tenths of a percent).
 * Pushing the 61st value overwrites the oldest: a graph of "the last 60
 * seconds" never needs to move memory around.
 */
struct ring {
    uint16_t values[HISTORY_LENGTH];
    uint32_t next;                  /* where the next value goes            */
    uint32_t count;                 /* how many are valid (<= HISTORY_LENGTH) */
};
void     ring_clear(struct ring *r);
void     ring_push(struct ring *r, uint32_t value);   /* clamped to PERMILLE_MAX */
/* The i-th valid value, 0 = the oldest, count - 1 = the newest. 0 if out
 * of range. */
uint16_t ring_get(const struct ring *r, uint32_t i);
uint16_t ring_latest(const struct ring *r);

/*
 * The difference between two samples of a processor's counters. Counters
 * are unsigned and only grow, so new - old is right even across a
 * wrap-around (modular arithmetic). What can go wrong:
 *   CPU_DELTA_STALE   no tick at all in between (the counter didn't move:
 *                     a stalled timer, or two samples too close together)
 *   CPU_DELTA_RESET   more ticks than could possibly have happened
 *                     (`max_ticks`): the counter started again - a new
 *                     baseline, not a measurement
 * Only CPU_DELTA_OK fills in a usable delta. Idle is clamped to total, so
 * a damaged sample can never give a negative busy time.
 */
enum cpu_delta_result { CPU_DELTA_OK, CPU_DELTA_STALE, CPU_DELTA_RESET };
struct cpu_delta {
    uint64_t total;
    uint64_t idle;
};
enum cpu_delta_result cpu_delta(uint64_t old_total, uint64_t old_idle, uint64_t new_total,
                                uint64_t new_idle, uint64_t max_ticks, struct cpu_delta *out);
/* How busy, 0..1000 (tenths of a percent), from a delta. */
uint32_t cpu_busy_permille(const struct cpu_delta *d);
/* The most ticks a processor can count in `elapsed_ms` at `per_second`
 * ticks a second, with generous slack (late samples, fast timers). */
uint64_t cpu_max_ticks(uint64_t elapsed_ms, uint32_t per_second);

/*
 * A program's share of the WHOLE machine over the last interval, in
 * tenths of a percent: CPU time used / (elapsed time x processors). One
 * program busy on one of four processors shows 25%, as in Windows.
 */
uint32_t process_cpu_permille(uint64_t cpu_ms_delta, uint64_t elapsed_ms, uint32_t cpus);

/* One row of the Processes table. */
struct proc_row {
    int64_t  pid;
    int64_t  parent_pid;
    char     name[PROGRAM_NAME_MAX];
    bool     finished;              /* ended, exit code not collected yet   */
    int32_t  exit_code;
    uint32_t flags;                 /* PROCESS_ENTRY_SYSTEM, _FOREGROUND    */
    uint64_t memory_bytes;
    uint32_t threads;
    uint32_t handles;
    uint64_t cpu_time_ms;           /* total, all its life                  */
    uint64_t start_ms;
    uint32_t cpu_permille;          /* share of the machine, last interval  */
};

/*
 * Fill in cpu_permille of every row from the previous sample. Both arrays
 * are in increasing pid order (the kernel lists them so), so one merge
 * pass pairs them up. A program missing from the previous sample started
 * during the interval: all of its CPU time is from this interval.
 */
void rows_compute_cpu(struct proc_row *rows, size_t count, const struct proc_row *old,
                      size_t old_count, uint64_t elapsed_ms, uint32_t cpus);

/* The columns, and the keys the table can be sorted by. */
enum column {
    COLUMN_NAME, COLUMN_PID, COLUMN_STATUS, COLUMN_CPU, COLUMN_MEMORY, COLUMN_THREADS,
    COLUMN_HANDLES, COLUMN_COUNT
};
/* Compare two rows by a column, ascending; 0 if equal in that column. */
int  row_compare(const struct proc_row *a, const struct proc_row *b, enum column key);
/* Does the row match the search text? Empty matches everything; otherwise
 * the name contains it (ignoring case), or it is the start of the pid. */
bool row_matches(const struct proc_row *row, const char *filter);
/*
 * The visible order: the indexes of the rows that match `filter`, sorted
 * by `key` (descending if asked). STABLE: rows equal in that column keep
 * their order in `rows` (by pid), so a table sorted by CPU doesn't shuffle
 * its idle programs around every second. Returns how many.
 */
size_t build_view(const struct proc_row *rows, size_t count, const char *filter,
                  enum column key, bool descending, uint16_t *view);

/* "1.4 MB", "512 KB", "0 KB" - like Windows, never more than 4 digits. */
void format_bytes(uint64_t bytes, char *out, size_t size);
/* "12.3%": one decimal, except "0%" and "100%" (as Windows shows them). */
void format_permille(uint32_t permille, char *out, size_t size);
/* "d:hh:mm:ss", as Windows' "Up time". */
void format_uptime(uint64_t ms, char *out, size_t size);
/* "Running", "Ended (killed)", "Ended (exit code 3)", ... */
void format_status(const struct proc_row *row, char *out, size_t size);

/* selftest.c: 0 if every check passed. */
int selftest_run(void);

/* ------------------------------------------------------------ sample.c -- */

/* Everything measured, plus the history needed for graphs. */
struct monitor {
    /* Programs: this sample and the previous one (for CPU %), pid order. */
    struct proc_row rows[PROCESS_LIST_MAX];
    size_t          row_count;
    struct proc_row old_rows[PROCESS_LIST_MAX];
    size_t          old_count;
    bool            list_full;      /* the kernel's limit was reached       */
    uint32_t        running;        /* programs not finished                */
    uint32_t        threads;        /* their threads                        */

    /* Processors: raw counters now and before; busy % per processor. */
    struct cpu_stats cpus[CPU_STATS_MAX];
    size_t           cpu_count;
    struct cpu_stats old_cpus[CPU_STATS_MAX];
    size_t           old_cpu_count;
    uint16_t         cpu_permille[CPU_STATS_MAX];   /* last good value each */
    struct ring      cpu_history[CPU_STATS_MAX];    /* by position in cpus  */
    uint32_t         total_permille;                /* all of them together */
    struct ring      total_history;

    /* Memory. */
    struct system_info system;
    uint64_t         memory_used;   /* managed RAM in use                   */
    uint32_t         memory_permille;
    struct ring      memory_history;

    uint64_t         sample_ms;     /* uptime of the last sample            */
    uint64_t         samples;       /* how many were taken                  */
    /* The last failure of each kind (0 = fine): the window says so, and
     * keeps showing the previous numbers. */
    int              list_error;
    int              cpu_error;
    int              system_error;
};

/* Take a sample now (process list, processor counters, memory). Never
 * fails as a whole: what could not be read keeps its old value and the
 * error is noted in the monitor. */
void monitor_sample(struct monitor *m);

/* -------------------------------------------------------------- ui.c -- */

/* The look: Windows 11's light theme. */
#define COLOR_BACKGROUND    gfx_rgb(0xF3, 0xF3, 0xF3)   /* Mica, behind it all  */
#define COLOR_BACKGROUND_2  gfx_rgb(0xEC, 0xF0, 0xF6)   /* its cool tint at the top */
#define COLOR_PANEL         gfx_rgb(0xF9, 0xF9, 0xF9)   /* the page area        */
#define COLOR_CARD          gfx_rgb(0xFF, 0xFF, 0xFF)
#define COLOR_STROKE        gfx_rgb(0xE5, 0xE5, 0xE5)   /* borders, separators  */
#define COLOR_STROKE_STRONG gfx_rgb(0xD1, 0xD1, 0xD1)
#define COLOR_TEXT          gfx_rgb(0x1A, 0x1A, 0x1A)
#define COLOR_TEXT_2        gfx_rgb(0x5F, 0x5F, 0x5F)   /* secondary text       */
#define COLOR_TEXT_DISABLED gfx_rgb(0xA0, 0xA0, 0xA0)
#define COLOR_ACCENT        gfx_rgb(0x00, 0x5F, 0xB8)   /* Windows 11 blue      */
#define COLOR_ACCENT_LIGHT  gfx_rgb(0xDF, 0xEB, 0xF7)   /* selection            */
#define COLOR_HOVER         gfx_rgba(0x00, 0x00, 0x00, 0x0A)
#define COLOR_PRESSED       gfx_rgba(0x00, 0x00, 0x00, 0x14)
#define COLOR_CPU           gfx_rgb(0x11, 0x7D, 0xBB)   /* CPU graphs           */
#define COLOR_MEMORY        gfx_rgb(0x8B, 0x12, 0xAE)   /* memory graphs        */
#define COLOR_DANGER        gfx_rgb(0xC4, 0x2B, 0x1C)

struct fonts {
    const struct gfx_font *small;   /* 11 */
    const struct gfx_font *normal;  /* 13 */
    const struct gfx_font *bold;    /* 13 semibold */
    const struct gfx_font *medium;  /* 16 semibold */
    const struct gfx_font *title;   /* 20 semibold */
    const struct gfx_font *large;   /* 28 semibold */
    const struct gfx_font *value;   /* 20 regular: big numbers */
};
extern struct fonts fonts;
void ui_init(void);

/* A pale yellow-to-orange background for a cell, by how "hot" it is
 * (0..1000), as Windows 11 tints its CPU and Memory columns. */
uint32_t heat_color(uint32_t permille);

/* Icons, drawn as vector shapes (no image files): each fits a size x size
 * box at (x, y). */
void icon_processes(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_performance(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_menu(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_search(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_end_task(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_close(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_app(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, bool system);
void icon_info(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, bool error);
void icon_chevron(struct gfx_surface *s, int32_t cx, int32_t cy, bool up, uint32_t color);

/* A flat command button (icon + label) as in Windows 11's command bar. */
enum button_style { BUTTON_FLAT, BUTTON_ACCENT, BUTTON_STANDARD };
void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label,
                 enum button_style style, bool hover, bool enabled);

/*
 * A graph of a history: newest value at the right edge, one sample every
 * (width / (HISTORY_LENGTH - 1)) pixels, filled underneath. `grid` draws
 * the light 10 x 10 grid of the big graphs; it scrolls with `phase` (the
 * sample count) so the grid moves with the data, as in Windows.
 */
void draw_graph(struct gfx_surface *s, struct gfx_rect r, const struct ring *history,
                uint32_t color, bool grid, uint64_t phase);

/* Fill rectangle r, but with only the TOP-LEFT corner rounded. */
void fill_top_left_rounded(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                           uint32_t fill, uint32_t stroke);

/* ------------------------------------------------------------ the app -- */

enum page { PAGE_PROCESSES, PAGE_PERFORMANCE, PAGE_COUNT };
enum perf_item { PERF_CPU, PERF_MEMORY, PERF_COUNT };

#define FILTER_MAX 40               /* bytes of search text                  */

struct app {
    struct wm_window *window;
    bool     visible;               /* false while minimized                 */
    enum page page;
    struct monitor monitor;

    /* Processes page. */
    enum column sort_key;
    bool     sort_descending;
    uint16_t view[PROCESS_LIST_MAX];    /* rows shown, in order (indexes)    */
    size_t   view_count;
    int64_t  selected_pid;          /* 0 = none; kept across refreshes       */
    size_t   scroll;                /* first row shown (index into view)     */
    int      hover_row;             /* index into view, or -1                */
    int      hover_column;          /* header under the pointer, or -1       */
    bool     dragging_thumb;        /* the scroll bar's thumb                */
    int32_t  drag_grab;             /* pointer offset within the thumb       */
    char     filter[FILTER_MAX];
    bool     search_focused;

    /* Performance page. */
    enum perf_item perf_item;
    int      hover_perf;            /* item under the pointer, or -1         */

    /* Chrome. */
    bool     nav_expanded;          /* the user's choice (hamburger)         */
    int      hover_nav;             /* -1, 0 = menu button, 1 + page         */
    bool     hover_end;             /* the End task button                   */
    bool     hover_close;           /* standalone: our own close button      */
    bool     hover_search;

    /* The "End task" confirmation. */
    bool     confirm_open;
    int64_t  confirm_pid;
    char     confirm_name[PROGRAM_NAME_MAX];
    int      hover_confirm;         /* 0 none, 1 End process, 2 Cancel        */

    /* A line of feedback under the header ("spin was ended"). */
    char     message[160];
    bool     message_error;
    uint64_t message_until;         /* uptime when it disappears            */

    bool     quit;
};
extern struct app app;

/* The window's parts, computed from its size (main.c). */
struct layout {
    struct gfx_rect all;
    struct gfx_rect top;            /* the top bar: search (+ title, close)  */
    struct gfx_rect search;
    struct gfx_rect close;          /* empty unless standalone               */
    struct gfx_rect nav;            /* the navigation rail                   */
    struct gfx_rect nav_menu;       /* its hamburger button                  */
    struct gfx_rect nav_items[PAGE_COUNT];
    bool            nav_labels;     /* wide enough for the labels            */
    struct gfx_rect content;        /* the page panel                        */
    struct gfx_rect header;         /* page title + command                  */
    struct gfx_rect end_button;     /* empty on pages without it             */
    struct gfx_rect message;        /* empty without a message               */
    struct gfx_rect body;           /* what the page itself draws in         */
};
void layout_compute(const struct gfx_surface *s, struct layout *l);

/* Ask for a redraw of parts of the window (main.c). */
#define DIRTY_TOP      (1u << 0)
#define DIRTY_NAV      (1u << 1)
#define DIRTY_CONTENT  (1u << 2)
#define DIRTY_ALL      (DIRTY_TOP | DIRTY_NAV | DIRTY_CONTENT)
void app_invalidate(unsigned what);
/* Show a line of feedback for a few seconds. */
void app_message(bool error, const char *format, ...) PRINTF_FORMAT(2, 3);
/* Ask before ending the selected program (main.c). */
void app_confirm_end(void);
/* Switch page. */
void app_set_page(enum page page);

/* --------------------------------------------------------- processes.c -- */

/* Rebuild the visible order after a sample, a new sort or filter; keeps
 * the selection (by pid) and the scroll position. */
void processes_refresh_view(void);
void processes_draw(struct gfx_surface *s, const struct layout *l);
/* Pointer and keys; true if the event was used. */
bool processes_pointer(const struct layout *l, const struct input_event *e);
bool processes_key(const struct layout *l, const struct input_event *e);
/* The selected program's row, or NULL. */
const struct proc_row *processes_selected(void);
/* Text for the header's totals. */
void processes_header_totals(char *cpu, size_t cpu_size, char *memory, size_t memory_size);

/* ------------------------------------------------------- performance.c -- */

void performance_draw(struct gfx_surface *s, const struct layout *l);
bool performance_pointer(const struct layout *l, const struct input_event *e);
bool performance_key(const struct input_event *e);

#endif
