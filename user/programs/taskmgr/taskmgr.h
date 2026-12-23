/*
 * taskmgr.h - the Task Manager: what its parts share.
 *
 * The Task Manager shows the running programs (Processes page), how the
 * machine's resources are used - processors, memory, disks, network,
 * sound - (Performance page), and can end a program. It is split so that
 * the arithmetic can be tested without a screen:
 *
 *   model.c        pure computation: ring buffers, counter deltas, rates
 *                  and percentages, the memory composition, sorting and
 *                  filtering the process table, the columns, which menu
 *                  items make sense, process trees, number formatting.
 *                  No system calls, no drawing - so `taskmgr --selftest`
 *                  (selftest.c) can feed it made-up samples and check
 *                  every answer.
 *   sample.c       the periodic sample: asks the kernel (SYS_PROCESS_LIST,
 *                  SYS_CPU_STATS, SYS_SYSTEM_INFO, SYS_STATS, SYS_DISK,
 *                  SYS_NET, SYS_AUDIO) and turns the answers into the
 *                  model's tables and histories.
 *   ui.c           drawing pieces: colours, fonts, icons, graphs with
 *                  their tooltips (the buttons, the dialog and the
 *                  palette are the shared look's, look/look.h).
 *   menu.c         the right-click menus (a process, the column headings,
 *                  a graph), drawn inside the window, with submenus.
 *   dialogs.c      the "End task?" confirmation and the Properties box.
 *   processes.c    the Processes page: the table, its columns, selection,
 *                  scrolling, sorting, the search filter.
 *   performance.c  the Performance page: one view per resource, each with
 *                  a live graph and the numbers behind it.
 *   settings_page.c the Settings page: update speed, graphs, columns.
 *   main.c         the window, the layout, the navigation rail, the
 *                  actions (end, copy, open the file's folder), settings,
 *                  and the event loop.
 *
 * HOW "CPU %" (AND EVERY OTHER RATE) IS MEASURED
 * The kernel only counts: for each processor, timer ticks since it started
 * and how many of them its idle thread got; for each program, the CPU time
 * it has used; for each disk the sectors moved; for each network adapter
 * the bytes sent and received. Those numbers only grow. A task manager
 * samples them once a second and divides the DIFFERENCES - "of the 1000
 * ticks of the last second, 250 were idle: 75% busy", "12,000 more bytes
 * than a second ago: 12 KB/s". That is how every real task manager works,
 * and why the first second shows nothing yet.
 *
 * MEMORY
 * Everything is in static arrays sized by the kernel's own limits
 * (PROCESS_LIST_MAX programs, CPU_STATS_MAX processors, DISK_MAX disks,
 * NET_ADAPTERS_MAX adapters), so after the window is open nothing can run
 * out of memory: no malloc at all, nothing allocated per sample or per
 * frame.
 */
#ifndef TASKMGR_H
#define TASKMGR_H

#include "kovalen.h"
#include "clipboard.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "settings.h"
#include "look/look.h"
#include "init_client.h"
#include "startup.h"
#include "security.h"

/* ------------------------------------------------------------- model.c -- */

#define HISTORY_LENGTH     60       /* samples kept: one graph's width      */
#define PERMILLE_MAX       1000     /* percentages are kept in tenths       */

/*
 * A ring buffer of the last HISTORY_LENGTH values. Pushing the 61st value
 * overwrites the oldest: a graph of "the last 60 samples" never needs to
 * move memory around. The values are whatever the graph shows: tenths of
 * a percent for the CPU and memory, bytes or bits per second for disks
 * and the network - 64 bits, so no rate can overflow.
 */
struct ring {
    uint64_t values[HISTORY_LENGTH];
    uint32_t next;                  /* where the next value goes            */
    uint32_t count;                 /* how many are valid (<= HISTORY_LENGTH) */
};
void     ring_clear(struct ring *r);
void     ring_push(struct ring *r, uint64_t value);
/* The i-th valid value, 0 = the oldest, count - 1 = the newest. 0 if out
 * of range. */
uint64_t ring_get(const struct ring *r, uint32_t i);
uint64_t ring_latest(const struct ring *r);
/* The largest valid value (0 when empty): what a graph scales to. */
uint64_t ring_max(const struct ring *r);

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

/*
 * How fast a growing counter grew: (now - before) per second, over
 * `elapsed_ms`. 0 when there is no interval, and 0 when the counter went
 * DOWN - a device that was removed and came back starts counting from 0
 * again; that is a new baseline, not a negative rate (and certainly not
 * 2^64 bytes a second). Rounded to the nearest unit; never overflows.
 */
uint64_t counter_rate(uint64_t before, uint64_t now, uint64_t elapsed_ms);

/*
 * The top of a graph's scale for a largest value `max`: the next "round"
 * number - 1, 2 or 5 times a power of ten - at or above it, and at least
 * `floor` (so a quiet network shows a flat line on a 10 Kbps scale, not
 * noise blown up to full height). What Windows does for its Ethernet and
 * Disk graphs.
 */
uint64_t graph_scale(uint64_t max, uint64_t floor);

/*
 * Which sample of a graph is under pointer x: graphs put the newest of
 * `count` samples at the right edge of `area` (x .. x + w - 1) and space
 * them (w - 1) / (HISTORY_LENGTH - 1) pixels apart. Returns the index
 * into the ring (0 = oldest valid), the nearest one, or -1 when x is
 * outside the area or left of the oldest sample.
 */
int graph_index_at(int32_t x, int32_t area_x, int32_t area_w, uint32_t count);

/* One row of the Processes table. */
struct proc_extra;
struct proc_row {
    int64_t  pid;
    int64_t  parent_pid;
    char     name[PROGRAM_NAME_MAX];
    bool     finished;              /* ended, exit code not collected yet   */
    int32_t  exit_code;
    uint32_t flags;                 /* PROCESS_ENTRY_SYSTEM, _FOREGROUND    */
    uint32_t uid;
    uint64_t memory_bytes;
    uint32_t threads;
    uint32_t handles;
    uint64_t cpu_time_ms;           /* total, all its life                  */
    uint64_t start_ms;
    uint32_t cpu_permille;          /* share of the machine, last interval  */
    const char *user;               /* the account's name ("" unknown)      */
    const struct proc_extra *extra; /* path, command line; NULL unknown     */
};

/* What never changes about a running program, asked once per pid
 * (SYS_STATS, STATS_PROCESS) and kept: its file and its command line. */
struct proc_extra {
    int64_t  pid;                   /* 0 = a free slot                      */
    bool     known;                 /* the kernel answered                  */
    char     path[PROCESS_DETAIL_TEXT_MAX];
    char     command_line[PROCESS_DETAIL_TEXT_MAX];
};

/*
 * Fill in cpu_permille of every row from the previous sample. Both arrays
 * are in increasing pid order (the kernel lists them so), so one merge
 * pass pairs them up. A program missing from the previous sample started
 * during the interval: all of its CPU time is from this interval.
 */
void rows_compute_cpu(struct proc_row *rows, size_t count, const struct proc_row *old,
                      size_t old_count, uint64_t elapsed_ms, uint32_t cpus);

/*
 * THE COLUMNS. Any of them can be shown or hidden (right-click on the
 * headings, or the Settings page); Name always shows. Each has a word
 * for the settings file, a width, and a PRIORITY: when the window is too
 * narrow for all chosen columns, the lowest priority ones are left out
 * of the layout (not out of the choice - they come back when it widens).
 */
enum column {
    COLUMN_NAME, COLUMN_PID, COLUMN_STATUS, COLUMN_USER, COLUMN_CPU, COLUMN_CPU_TIME,
    COLUMN_MEMORY, COLUMN_THREADS, COLUMN_HANDLES, COLUMN_PARENT, COLUMN_STARTED,
    COLUMN_PATH, COLUMN_COMMAND, COLUMN_PRIORITY, COLUMN_COUNT
};
struct column_info {
    const char *label;              /* the heading                          */
    const char *key;                /* the word in taskmgr.conf             */
    int32_t     width;              /* pixels; 0: takes what is left (Name) */
    bool        numeric;            /* right-aligned; sorts biggest first   */
    uint8_t     priority;           /* higher stays longer when narrow      */
    bool        shown_by_default;
};
extern const struct column_info column_info[COLUMN_COUNT];
#define COLUMN_BIT(c)       (1u << (c))
#define COLUMNS_ALL         ((1u << COLUMN_COUNT) - 1)
uint32_t columns_default(void);
/* From the settings file's words (unknown words ignored); Name is always
 * added. */
uint32_t columns_from_words(const char *const *words, size_t count);
/* The words for `shown`, in column order; returns how many. */
size_t   columns_to_words(uint32_t shown, const char **words, size_t max);
/*
 * The widths of the columns for a table `available` pixels wide: each
 * chosen column at its width; Name takes what is left, between
 * NAME_MIN_WIDTH and NAME_MAX_WIDTH; the rest of any extra space is
 * shared by the others in proportion; columns of the lowest priority are
 * left out (width 0) while Name would get less than NAME_MIN_WIDTH. The
 * widths add up to exactly `available` (when it is at least Name's
 * minimum).
 */
#define NAME_MIN_WIDTH 150
#define NAME_MAX_WIDTH 300
void columns_layout(uint32_t shown, int32_t available, int32_t widths[COLUMN_COUNT]);

/* Compare two rows by a column, ascending; 0 if equal in that column. */
int  row_compare(const struct proc_row *a, const struct proc_row *b, enum column key);
/* Does the row match the search text? Empty matches everything; otherwise
 * the name or the file's path contains it (ignoring case), or it is the
 * start of the pid. */
bool row_matches(const struct proc_row *row, const char *filter);
/*
 * The visible order: the indexes of the rows that match `filter`, sorted
 * by `key` (descending if asked). STABLE: rows equal in that column keep
 * their order in `rows` (by pid), so a table sorted by CPU doesn't shuffle
 * its idle programs around every second. Returns how many.
 */
size_t build_view(const struct proc_row *rows, size_t count, const char *filter,
                  enum column key, bool descending, uint16_t *view);

/*
 * THE GROUPS of the Processes page, as Windows' "Apps / Background
 * processes / Windows processes":
 *   GROUP_USER     the person's own programs: their account's, except
 *                  services (a service running as them would still be the
 *                  system's) and process 1
 *   GROUP_SYSTEM   "Kovalen processes": process 1 (initk), every service
 *                  (PROCESS_ENTRY_SERVICE: started by process 1 or by
 *                  another service), and anything of root, of a service
 *                  account (uid 1-999) or of nobody (the login screen) -
 *                  plus the kernel's own line (its threads)
 *   GROUP_OTHER    other people's (uid 1000 and up, not ours): only when
 *                  more than one account has programs running
 * When the Task Manager runs as root, root's programs that are not
 * services (its desktop, what it started) are "yours".
 */
enum proc_group { GROUP_USER, GROUP_SYSTEM, GROUP_OTHER, GROUP_COUNT };
#define UID_PEOPLE_FIRST 1000u
#define UID_NOBODY_ID    65534u
enum proc_group process_group(const struct proc_row *row, uint32_t our_uid);
const char *group_title(enum proc_group group);
/* Its word in taskmgr.conf ("yours", "kovalen", "others"). */
const char *group_key(enum proc_group group);

/*
 * The grouped view: build_view's rows (filtered, sorted), split into the
 * groups in the order above, each after a header item VIEW_HEADER(g);
 * a collapsed group (bit 1 << g of `collapsed`) keeps its header only.
 * Empty groups get no header. `kernel_line` adds VIEW_KERNEL first in the
 * Kovalen group, followed by one VIEW_KTHREAD(k) per kernel thread
 * (kthreads[k], K145), in the sort's order where the key is the name, CPU
 * or CPU time, else in the order they were made. The kernel's line shows
 * when "Kernel" or one of its threads matches the filter; a thread shows
 * when it or "Kernel" does. Sorting works within each group. Returns how
 * many items; `counts[g]` (may be NULL) gets how many rows each group
 * has, collapsed or not (the kernel's threads not counted).
 */
#define VIEW_HEADER(g)     ((uint16_t)(0x8000u | (unsigned)(g)))
#define VIEW_KERNEL        ((uint16_t)0x4000u)
#define VIEW_KTHREAD(k)    ((uint16_t)(0x4001u + (unsigned)(k)))
#define VIEW_IS_ROW(v)     ((v) < 0x4000u)
#define VIEW_IS_HEADER(v)  (((v) & 0x8000u) != 0)
#define VIEW_IS_KTHREAD(v) ((v) > 0x4000u && (v) < 0x8000u)
#define VIEW_KTHREAD_INDEX(v) ((size_t)((v) - 0x4001u))
#define VIEW_GROUP(v)      ((enum proc_group)((v) & 0xFFu))

/*
 * K145: the kernel's own threads, one row each (SYS_STATS STATS_THREADS,
 * abi/stats.h), under the kernel's line. A kernel thread is not a
 * program: no pid, nothing to end, nothing to select. Its CPU share is
 * from two samples, as a program's (kthreads_compute_cpu); for anyone
 * but root the kernel gives CPU time in 100 ms steps, so a quiet thread
 * shows 0 most of the time and a busy one about right.
 */
#define KTHREAD_ROWS_MAX   256
struct kthread_row {
    uint64_t id;
    char     name[KERNEL_THREAD_NAME_MAX];
    uint64_t cpu_ns;                /* all its life                          */
    uint32_t cpu_permille;          /* share of the machine, last interval   */
    int32_t  cpu;                   /* running on, -1                        */
    uint8_t  state;                 /* KERNEL_THREAD_*                       */
    uint8_t  flags;                 /* KERNEL_THREAD_IDLE_WAIT, _COARSE      */
};
/* The kernel's answer as rows: names checked (ending inside their field,
 * nothing that moves the cursor), an unknown state kept as a number.
 * Returns how many (at most max). */
size_t kthreads_build(const struct kernel_thread_entry *in, size_t n, struct kthread_row *out,
                      size_t max);
/* cpu_permille of each row from the previous sample, matched by id (a
 * thread missing before started since: all its time is new). */
void kthreads_compute_cpu(struct kthread_row *rows, size_t count, const struct kthread_row *old,
                          size_t old_count, uint64_t elapsed_ms, uint32_t cpus);
/* "Running", "Ready", "Waiting", "Idle" (waits for work). */
const char *kthread_state_text(const struct kthread_row *row);

#define VIEW_MAX           (PROCESS_LIST_MAX + GROUP_COUNT + 1 + KTHREAD_ROWS_MAX)
size_t build_grouped_view(const struct proc_row *rows, size_t count, const char *filter,
                          enum column key, bool descending, uint32_t our_uid,
                          unsigned collapsed, bool kernel_line,
                          const struct kthread_row *kthreads, size_t kthread_count,
                          uint16_t *view, size_t counts[GROUP_COUNT]);

/*
 * The kernel's own line: what the processor did that no program's time
 * accounts for (busy minus the programs' share, never below 0), the
 * kernel's threads, its heap and page tables. The threads: as many as
 * the rows under it (`kernel_threads`, K145) when the kernel listed them;
 * else (kernel_threads < 0: an older kernel) all threads minus the
 * programs', the processors' idle threads included as before.
 */
struct kernel_line {
    uint32_t cpu_permille;
    uint32_t threads;
    uint64_t memory_bytes;
};
void kernel_line_compute(const struct proc_row *rows, size_t count, uint32_t total_permille,
                         uint64_t all_threads, long kernel_threads,
                         const struct memory_stats *memory, struct kernel_line *out);

/*
 * THE SERVICES PAGE's model: one row per service initk has, from its
 * LIST (names, states, flags) and a STATUS of each (description, pid,
 * account, why). services_build() merges them, checking what initk said
 * as any input: names that end inside their field and could be service
 * names, no service twice, states and flags kept as numbers (unknown
 * ones show as "unknown"); a STATUS that failed (or names another
 * service) leaves that row with what the LIST said. Returns how many
 * rows (at most `max`).
 */
#define SERVICES_MAX 64
struct service_row {
    char     name[INIT_SERVICE_NAME_SIZE];
    char     description[64];
    char     why[64];
    char     user[INIT_SERVICE_NAME_SIZE];   /* "" unknown                    */
    int64_t  pid;                            /* 0 none                        */
    uint64_t since_ms;
    uint32_t restarts;
    int32_t  last_exit;
    uint8_t  state;                          /* INIT_STATE_*                  */
    uint8_t  flags;                          /* INIT_SERVICE_*                */
    uint8_t  boot;                           /* INIT_BOOT_* (K148)            */
    uint8_t  boot_list;                      /* INIT_BOOT_LIST_*: will a change
                                              * at boot last? (STATUS only)   */
    bool     detailed;                       /* the STATUS answer is in       */
};
size_t services_build(const struct init_service_brief *briefs, size_t brief_count,
                      const struct init_service_status *statuses, const int *status_errors,
                      struct service_row *out, size_t max);

/* The Services page's buttons, and whether each may be offered. The rule
 * is initk's (docs/SERVICES.md section 6): only root may start, stop or
 * restart; nobody stops or restarts a protected one (root included); a
 * service left out of this boot can't be changed. Enable and disable
 * (K148: whether it starts at the next boot) are root's too, a service
 * left out of this boot included; a service the system needs can't be
 * disabled. initk checks again and has the last word - this only says
 * beforehand what it would answer. */
enum service_action { SERVICE_START, SERVICE_STOP, SERVICE_RESTART, SERVICE_ENABLE,
                      SERVICE_DISABLE, SERVICE_ACTION_COUNT };
struct service_context {
    bool init_up;                   /* initk answers                        */
    bool we_are_root;
    bool has_row;
    uint8_t state, flags, boot;
};
bool service_action_allowed(enum service_action a, const struct service_context *c, char *why,
                            size_t size);
uint32_t service_action_op(enum service_action a);    /* INIT_MSG_*         */
const char *service_action_verb(enum service_action a);  /* "start" ...      */
/* What initk's answer to an action means, in words ("Only root may stop a
 * service.", "sessionk is protected: ..."). */
void service_error_text(enum service_action a, const char *name, uint8_t flags, int err,
                        char *out, size_t size);
/* "ready" etc., with the reason for failed: "failed: crashed 3 times". */
void service_state_text(const struct service_row *row, char *out, size_t size);

/*
 * A program and everything it started, for "End process tree": the pids
 * of `root`'s descendants (through parent_pid), children before their
 * parents, `root` itself last - the order to end them in, so no program
 * outlives its parent for a moment and starts something new. Only
 * running programs. Survives nonsense (a parent loop) without looping
 * forever. Returns how many were written (at most `max`; 0 if `root` is
 * not a running program).
 */
size_t process_tree(const struct proc_row *rows, size_t count, int64_t root, int64_t *out,
                    size_t max);

/*
 * THE CONTEXT MENU's ACTIONS on a program, and when each makes sense.
 * action_allowed() is the one rule for the menu, the End task button and
 * the keyboard: false with the reason in `why` (for the greyed-out item's
 * hint) when the action can't apply. The kernel has the last word anyway
 * (process_end's rules) - this only avoids offering what can't work.
 */
enum proc_action {
    ACT_END_TASK, ACT_END_TREE, ACT_OPEN_LOCATION, ACT_PROPERTIES,
    ACT_COPY_PID, ACT_COPY_NAME, ACT_COPY_PATH, ACT_COPY_COMMAND, ACT_COPY_DETAILS,
    /* SYS_SCHED (abi/thread.h): stop and go on, and the four priorities
     * (ACT_PRIORITY_IDLE + PRIORITY_*). */
    ACT_SUSPEND, ACT_RESUME,
    ACT_PRIORITY_IDLE, ACT_PRIORITY_LOW, ACT_PRIORITY_NORMAL, ACT_PRIORITY_HIGH,
    /* Through the desktop's window list (wm.h, K121): bring the program's
     * window to the front, or ask it to close (as its X: it may ask to
     * save, or say no) - the polite way, before ending it by force. */
    ACT_SWITCH_TO, ACT_CLOSE_WINDOW,
    ACT_COUNT
};
struct action_context {
    bool has_row;                   /* something is selected                */
    bool finished;                  /* it has ended already                 */
    bool is_self;                   /* it is the Task Manager itself        */
    uint32_t running_children;      /* programs it started, still running   */
    bool has_path;                  /* the kernel told us its file          */
    bool has_command_line;
    bool can_launch;                /* there is a desktop to open Files on  */
    bool suspended;                 /* stopped by Suspend                   */
    uint8_t priority;               /* PRIORITY_* (abi/thread.h)            */
    bool not_ours;                  /* another user's, and we are not root  */
    bool we_are_root;               /* only root raises above normal        */
    bool is_ancestor;               /* it started the Task Manager (or an
                                       ancestor did): suspending it would
                                       freeze us too                       */
    uint32_t window;                /* its window in the desktop's list, 0:
                                       none we may see (or no desktop)     */
};
bool action_allowed(enum proc_action action, const struct action_context *c, char *why,
                    size_t size);

/*
 * THE MEMORY COMPOSITION BAR: how the RAM is shared out, left to right.
 * memory_composition() turns the kernel's numbers (struct memory_stats,
 * abi/stats.h) into these parts, in bytes, so that they ADD UP to
 * `reported`: the parts are read one after another while the machine
 * runs, so they can disagree a little; each is clamped to what is left,
 * and "kernel, other" (stacks, drivers' buffers...) is what remains of
 * the memory in use after the parts that are counted.
 */
enum mem_part {
    MEM_PROGRAMS, MEM_SHARED, MEM_KERNEL_HEAP, MEM_PAGE_TABLES, MEM_KERNEL_OTHER,
    MEM_FILE_CACHE, MEM_FREE, MEM_RESERVED, MEM_PART_COUNT
};
void memory_composition(const struct memory_stats *m, uint64_t parts[MEM_PART_COUNT]);

/* "1.4 MB", "512 KB", "0 KB" - like Windows, never more than 4 digits. */
void format_bytes(uint64_t bytes, char *out, size_t size);
/* "12.3%": one decimal, except "0%" and "100%" (as Windows shows them). */
void format_permille(uint32_t permille, char *out, size_t size);
/* "d:hh:mm:ss", as Windows' "Up time". */
void format_uptime(uint64_t ms, char *out, size_t size);
/* "Running", "Ended (killed)", "Ended (exit code 3)", ... */
/* "Idle", "Low", "Normal", "High" (PRIORITY_*), "?" for anything else. */
const char *priority_name(unsigned priority);
void format_status(const struct proc_row *row, char *out, size_t size);
/* A network speed in BITS per second, decimal as networks count it:
 * "0 bps", "850 bps", "12.3 Kbps", "4.5 Mbps", "1.0 Gbps". */
void format_bits_rate(uint64_t bits_per_second, char *out, size_t size);
/* A disk speed in BYTES per second, binary like format_bytes: "0 B/s",
 * "512 B/s", "12.3 KB/s", "4.5 MB/s", "1.2 GB/s". */
void format_bytes_rate(uint64_t bytes_per_second, char *out, size_t size);
/* 1234567 -> "1,234,567". */
void format_count(uint64_t n, char *out, size_t size);
/* A length of time in words: "45 s", "12 min", "3 h 25 min", "2 d 3 h". */
void format_duration(uint64_t seconds, char *out, size_t size);
/* CPU time "h:mm:ss" (hours keep growing: "125:03:00"). */
void format_cpu_time(uint64_t ms, char *out, size_t size);
/* The clock time (UTC, as the desktop's clock) of a Unix time: "14:03:12". */
void format_clock(int64_t unix_seconds, char *out, size_t size);
/* A processor speed: "800 MHz", "2.40 GHz"; "" for 0 (unknown). */
void format_mhz(uint32_t mhz, char *out, size_t size);
/* "10.0.2.15"; "-" for 0 (none). */
void format_ipv4(uint32_t address, char *out, size_t size);
/* "52:54:00:12:34:56". */
void format_mac(const uint8_t mac[6], char *out, size_t size);

/* selftest.c: 0 if every check passed. */
int selftest_run(void);

/* scene.c: the window drawn headless from a made-up machine (fixed
 * programs, histories and clock), for the reference pictures the
 * self-test hashes (golden.h). Into a new surface whose pixels the
 * caller frees; 0, or -ENOMEM. */
enum { TASKMGR_SCENE_PROCESSES, TASKMGR_SCENE_MENU, TASKMGR_SCENE_CPU, TASKMGR_SCENE_MEMORY,
       TASKMGR_SCENE_SERVICES, TASKMGR_SCENE_COUNT };
int taskmgr_scene(int which, struct gfx_surface *out);
/* main.c: the whole window into `s` from `app` (menus, dialogs on top). */
void taskmgr_picture(struct gfx_surface *s);

/* ------------------------------------------------------------ sample.c -- */

/* How often everything is measured (Settings: update speed). */
enum speed { SPEED_FAST, SPEED_NORMAL, SPEED_SLOW, SPEED_PAUSED, SPEED_COUNT };
uint64_t speed_interval_ms(enum speed speed);   /* 0 for PAUSED */

/* One disk, as the Performance page shows it. */
#define VOLUMES_PER_DISK 8
struct volume_row {
    char     device[DISK_NAME_MAX];     /* "sata0p1"                     */
    char     mount[64];                 /* "/disk"; "" not mounted       */
    char     label[36];
    char     kind[16];                  /* "FAT32", "NTFS", ...          */
    uint64_t bytes, free;               /* free valid if free_known      */
    bool     free_known;
};
struct disk_row {
    char     name[DISK_NAME_MAX];       /* "sata0"                       */
    char     model[48];
    uint64_t sectors;
    uint32_t bus, flags;                /* DISK_BUS_*, DISK_READ_ONLY... */
    char     read_only_reason[48];
    uint64_t sectors_read, sectors_written, io_errors;  /* counters      */
    uint64_t read_rate, write_rate;     /* bytes per second, last sample */
    bool     have_rate;                 /* a second sample came          */
    struct ring read_history, write_history;            /* bytes/s       */
    struct volume_row volumes[VOLUMES_PER_DISK];
    size_t   volume_count;
    bool     seen;                      /* still there (sample.c)        */
};

/* One network adapter. */
struct net_row {
    struct net_adapter_info info;       /* the kernel's whole answer     */
    uint64_t rx_rate, tx_rate;          /* BITS per second, last sample  */
    bool     have_rate;
    struct ring rx_history, tx_history; /* bits/s                        */
    bool     seen;
};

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
    uint32_t        handles;        /* their handles                        */

    /* Processors: raw counters now and before; busy % per processor. */
    struct cpu_stats cpus[CPU_STATS_MAX];
    size_t           cpu_count;
    struct cpu_stats old_cpus[CPU_STATS_MAX];
    size_t           old_cpu_count;
    uint16_t         cpu_permille[CPU_STATS_MAX];   /* last good value each */
    struct ring      cpu_history[CPU_STATS_MAX];    /* by position in cpus  */
    uint32_t         total_permille;                /* all of them together */
    struct ring      total_history;
    /* What the processor says about itself (CPUID, once) and measures. */
    char             cpu_brand[49];
    char             cpu_vendor[13];
    bool             cpu_virtual;   /* CPUID: running under a hypervisor    */
    uint32_t         cpu_base_mhz;  /* CPUID leaf 0x16 (0: not told)        */
    uint32_t         cpu_mhz;       /* measured with the time-stamp counter */
    struct sched_summary sched;     /* SYS_STATS: context switches...       */
    /* The kernel's threads (K145): this sample and the previous one. */
    struct kthread_row kthreads[KTHREAD_ROWS_MAX];
    size_t           kthread_count;
    struct kthread_row old_kthreads[KTHREAD_ROWS_MAX];
    size_t           old_kthread_count;
    bool             kthreads_known;    /* the kernel answered STATS_THREADS */
    uint64_t         switch_rate;   /* context switches per second          */
    uint64_t         ipi_rate;

    /* Memory. */
    struct system_info system;
    struct memory_stats memory;     /* SYS_STATS: where the RAM is          */
    bool             have_memory_stats;
    uint64_t         memory_used;   /* managed RAM in use                   */
    uint32_t         memory_permille;
    struct ring      memory_history;

    /* Disks (SYS_DISK: DISK_IO every sample; DISK_LIST and DISK_LAYOUT
     * only when the description changed). */
    struct disk_row  disks[DISK_MAX];
    size_t           disk_count;
    uint64_t         disk_serial;   /* DISK_STATUS's, when last described   */

    /* Network (SYS_NET). */
    struct net_status net;
    struct net_row   adapters[NET_ADAPTERS_MAX];
    size_t           adapter_count;

    /* Sound (SYS_AUDIO); present = there is a device. */
    bool             audio_present;
    struct audio_info audio;
    uint64_t         audio_rate;    /* bytes played per second              */
    struct ring      audio_history;

    uint64_t         sample_ms;     /* uptime of the last sample            */
    uint64_t         samples;       /* how many were taken                  */
    uint64_t         sample_cost_us;/* how long the last sample took        */
#define SAMPLE_PARTS 7              /* cpus, scheduler, programs, memory,
                                     * disks, network, sound               */
    uint64_t         part_cost_us[SAMPLE_PARTS];    /* ...each part of it   */
    /* The last failure of each kind (0 = fine): the window says so, and
     * keeps showing the previous numbers. */
    int              list_error;
    int              cpu_error;
    int              system_error;
    int              disk_error;
    int              net_error;
};

/* Take a sample now (every resource). Never fails as a whole: what could
 * not be read keeps its old value and the error is noted in the monitor. */
void monitor_sample(struct monitor *m);
/* Ask the processor about itself (CPUID); once, at start. */
void monitor_identify_cpu(struct monitor *m);
/* The account names (SYS_ACCOUNT_LIST), for the User column; once. */
void monitor_load_accounts(void);
/* The extra facts about `pid` (path, command line), NULL if unknown. */
const struct proc_extra *monitor_extra(int64_t pid);
/* A microsecond clock (the time-stamp counter, calibrated by sample.c),
 * for measuring how long drawing and sampling take; 0 until calibrated. */
uint64_t monitor_micros(void);

/* -------------------------------------------------------------- ui.c -- */

/* The look: the desktop's dark, flat Pantheon look (look/look.h). */
#define COLOR_BACKGROUND    LOOK_SIDEBAR                /* top bar and rail      */
#define COLOR_PANEL         LOOK_WINDOW                 /* the page area         */
#define COLOR_CARD          LOOK_CARD
#define COLOR_GRAPH         gfx_rgb(0x1E, 0x1E, 0x1E)   /* behind the graphs     */
#define COLOR_STROKE        LOOK_SEPARATOR              /* separators            */
#define COLOR_STROKE_STRONG LOOK_CARD_BORDER            /* borders               */
#define COLOR_TEXT          LOOK_TEXT
#define COLOR_TEXT_2        LOOK_TEXT_2                 /* secondary text        */
#define COLOR_TEXT_3        LOOK_TEXT_3                 /* hints                 */
#define COLOR_TEXT_DISABLED LOOK_DISABLED
#define COLOR_ACCENT        LOOK_ACCENT
#define COLOR_SELECTED      gfx_rgba(0x2D, 0x7D, 0xD2, 0x70)    /* a selected row */
#define COLOR_HOVER         LOOK_HOVER
#define COLOR_PRESSED       LOOK_PRESSED
#define COLOR_CPU           LOOK_ACCENT                 /* CPU graphs            */
#define COLOR_MEMORY        gfx_rgb(0xA8, 0x6B, 0xE0)   /* memory graphs         */
#define COLOR_DISK          gfx_rgb(0x4C, 0xC3, 0x6E)   /* disk graphs           */
#define COLOR_NET           gfx_rgb(0xE8, 0x9A, 0x3C)   /* network graphs        */
#define COLOR_SOUND         gfx_rgb(0xE0, 0x5C, 0x8A)   /* sound graph           */
#define COLOR_DANGER        LOOK_DANGER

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

/* A see-through amber tint for a cell, by how "hot" it is (0..1000), as
 * Windows tints its CPU and Memory columns; 0 for an idle one. */
uint32_t heat_color(uint32_t permille);

/* The colour of each part of the memory composition bar, and its name. */
uint32_t    mem_part_color(enum mem_part part);
const char *mem_part_name(enum mem_part part);

/* Icons, drawn as vector shapes (no image files): each fits a size x size
 * box at (x, y). */
void icon_processes(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_performance(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_settings(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_services(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_startup(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_menu(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_search(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_end_task(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_close(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, uint32_t color);
void icon_app(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, bool system);
void icon_info(struct gfx_surface *s, int32_t x, int32_t y, int32_t size, bool error);
void icon_chevron(struct gfx_surface *s, int32_t cx, int32_t cy, bool up, uint32_t color);

/*
 * A graph of one or two histories: newest value at the right edge, one
 * sample every (width / (HISTORY_LENGTH - 1)) pixels. The first series is
 * drawn as a smooth (anti-aliased) line over a see-through fill of its
 * colour, the second (if any) as a lighter line without fill - Windows'
 * "Receive" and "Send". Values are scaled so `scale` is the top edge.
 * `grid` draws the faint 10 x 10 grid of the big graphs; it scrolls with
 * `phase` (the sample count) so the grid moves with the data, as in
 * Windows. `hover` >= 0 marks that sample with a vertical guide line and
 * dots (the tooltip is drawn separately, draw_tooltip).
 */
struct graph_series {
    const struct ring *history;
    uint32_t color;
};
void draw_graph(struct gfx_surface *s, struct gfx_rect r, const struct graph_series *series,
                size_t series_count, uint64_t scale, bool grid, uint64_t phase, int hover);
/* The rectangle inside a graph's border where the samples are drawn
 * (graph_index_at measures against it). */
struct gfx_rect graph_inner(struct gfx_rect r);
/* A small flyout with up to 4 lines of text near (x, y), kept inside
 * `bounds`. */
void draw_tooltip(struct gfx_surface *s, struct gfx_rect bounds, int32_t x, int32_t y,
                  const char *const *lines, size_t count);

/* Fill rectangle r, but with only the TOP-LEFT corner rounded. */
void fill_top_left_rounded(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                           uint32_t fill, uint32_t stroke);

/* ------------------------------------------------------------ the app -- */

enum page { PAGE_PROCESSES, PAGE_PERFORMANCE, PAGE_SERVICES, PAGE_STARTUP, PAGE_SETTINGS,
            PAGE_COUNT };

/* The Performance page's views: what each card on its left stands for.
 * `index` picks the disk / adapter. */
enum perf_kind { PERF_CPU, PERF_MEMORY, PERF_DISK, PERF_NET, PERF_SOUND };
struct perf_item {
    enum perf_kind kind;
    uint32_t       index;
};
#define PERF_ITEMS_MAX (3 + DISK_MAX + NET_ADAPTERS_MAX)

#define FILTER_MAX 40               /* bytes of search text                  */

/* The graph the pointer is over (for its tooltip). */
struct graph_hover {
    bool            active;
    struct gfx_rect inner;          /* where its samples are                 */
    int             index;          /* the sample under the pointer          */
    int32_t         x, y;           /* the pointer                           */
    int             id;             /* which graph (performance.c)           */
};

struct app {
    struct wm_window *window;
    bool     visible;               /* false while minimized                 */
    enum page page;
    struct monitor monitor;
    enum speed speed;               /* how often to sample                   */

    /* Processes page. */
    uint32_t columns;               /* COLUMN_BIT()s chosen                  */
    enum column sort_key;
    bool     sort_descending;
    uint16_t view[VIEW_MAX];        /* what is shown, in order: rows (indexes),
                                       group headers, the kernel's line     */
    size_t   view_count;
    bool     grouped;               /* in groups (yours / Kovalen / others) */
    unsigned collapsed;             /* 1 << group: folded                    */
    int      focus_header;          /* the group header with the keyboard,
                                       -1: none (a program, or nothing)     */
    uint32_t our_uid;               /* the account we run as                 */
    bool     our_uid_known;
    struct kernel_line kernel;
    int64_t  selected_pid;          /* 0 = none; kept across refreshes       */
    size_t   scroll;                /* first row shown (index into view)     */
    int      hover_row;             /* index into view, or -1                */
    int      hover_column;          /* header under the pointer, or -1       */
    bool     dragging_thumb;        /* the scroll bar's thumb                */
    int32_t  drag_grab;             /* pointer offset within the thumb       */
    char     filter[FILTER_MAX];
    bool     search_focused;

    /* Performance page. */
    struct perf_item perf_items[PERF_ITEMS_MAX];
    size_t   perf_count;
    size_t   perf_selected;         /* index into perf_items                 */
    size_t   perf_scroll;           /* first card shown                      */
    int      hover_perf;            /* card under the pointer, or -1         */
    bool     cpu_per_core;          /* CPU: one graph per processor          */
    int      hover_toggle;          /* CPU view's Overall / Per core, or -1  */
    struct graph_hover graph;

    /* Services page. */
    char     service_selected[INIT_SERVICE_NAME_SIZE];
    size_t   service_scroll;
    int      hover_service;         /* row under the pointer, or -1          */
    int      hover_service_button;  /* SERVICE_* under the pointer, or -1    */

    /* Startup apps page. */
    char     startup_selected[STARTUP_ID_MAX];
    int      hover_startup;
    int      hover_startup_button;

    /* Settings page. */
    int      settings_focus;        /* the row with the keyboard             */
    int      hover_setting;

    /* Chrome. */
    bool     nav_expanded;          /* the user's choice (hamburger)         */
    int      hover_nav;             /* -1, 0 = menu button, 1 + page         */
    bool     hover_end;             /* the End task button                   */
    bool     hover_close;           /* standalone: our own close button      */
    bool     hover_search;

    /* A line of feedback under the header ("spin was ended"). */
    char     message[200];
    bool     message_error;
    uint64_t message_until;         /* uptime when it disappears            */

    /* Profiling: how long the last redraw took (microseconds). */
    uint64_t draw_cost_us;

    int64_t  self_pid;              /* our own pid (getpid; a fixed one in
                                       the reference pictures)             */
    bool     scene;                 /* drawn headless for the pictures:
                                       nothing asked of the desktop        */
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
    struct gfx_rect speed_label;    /* "Updates paused" etc., top right      */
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
/* Switch page. */
void app_set_page(enum page page);
/* Change the update speed (and say so). */
void app_set_speed(enum speed speed);
/* Show or hide a column (keeps Name). */
void app_toggle_column(enum column c);
void app_reset_columns(void);
/* Take a sample now (F5, and after ending a program). */
void app_sample_soon(void);

/* The actions on the selected program (main.c): the context menu, the End
 * task button and the keys all end up here. */
void app_action_context(struct action_context *c);
void app_do_action(enum proc_action action);
/* End these programs, in this order (the confirmation's "End"): says how
 * it went in the message line; ending ourselves closes the window last.
 * `name` is the program the user chose, for the message. */
void app_end_programs(const int64_t *pids, size_t count, const char *name);

/* --------------------------------------------------------- processes.c -- */

/* Rebuild the visible order after a sample, a new sort or filter; keeps
 * the selection (by pid) and the scroll position. */
void processes_refresh_view(void);
void processes_draw(struct gfx_surface *s, const struct layout *l);
/* Pointer and keys; true if the event was used (and the page changed). */
bool processes_pointer(const struct layout *l, const struct input_event *e);
bool processes_key(const struct layout *l, const struct input_event *e);
/* The selected program's row, or NULL. */
const struct proc_row *processes_selected(void);
/* Where the keyboard opens the context menu: under the selected row. */
void processes_menu_anchor(const struct layout *l, int32_t *x, int32_t *y);
/* Text for the header's totals. */
void processes_header_totals(char *cpu, size_t cpu_size, char *memory, size_t memory_size);
/* One cell's text (also used to copy a row). */
void processes_cell_text(const struct proc_row *row, enum column c, char *out, size_t size);
/* `taskmgr --kernel-threads`: the kernel's rows as text (K145). Exit 0/1. */
int processes_kernel_threads_cli(void);

/* ---------------------------------------------------------- services.c -- */

/* initk is asked by a thread of its own (it may take up to 3 s to answer
 * when it is busy; the window must not freeze). These run on the window's
 * thread. */
void services_start(void);
/* The page is shown (asks every 2 s) or not (asks nothing). */
void services_set_active(bool active);
/* Ask again now (F5). */
void services_refresh_now(void);
/* A new answer or an action's result came: take it (true: redraw). */
bool services_poll(void);
void services_draw(struct gfx_surface *s, const struct layout *l);
bool services_pointer(const struct layout *l, const struct input_event *e);
/* The reference pictures: the page shows these rows as initk's answer. */
void services_scene(const struct service_row *rows, size_t count);
bool services_key(const struct input_event *e);
/* The selected service's row, NULL if none. */
const struct service_row *services_selected(void);
void services_context(struct service_context *c);
/* Start / stop / restart the selected service; stop and restart of an
 * important one ask first (dialog_confirm_service). */
void services_do(enum service_action a);
/* After the confirmation: send it. */
void services_send(enum service_action a, const char *name);
/* `taskmgr --services` and `taskmgr --service ACTION NAME`: the same
 * code without a window (tests; the console). Exit codes as `service`'s:
 * 0 done, 1 refused or initk not reachable, 2 a wrong command line. */
int services_cli(int argc, char **argv);

/* ------------------------------------------------------ startup_page.c -- */

void startup_page_load(void);
void startup_draw(struct gfx_surface *s, const struct layout *l);
bool startup_pointer(const struct layout *l, const struct input_event *e);
bool startup_key(const struct input_event *e);
/* Add an entry from a typed command line (the Add dialog): 0 or an error
 * with the reason in `why`. */
int  startup_add_command(const char *command, char *why, size_t size);
/* The Add menu's choices (main.c's menus pass them on). */
void startup_menu_chosen(int action);

/* ------------------------------------------------------- performance.c -- */

/* Rebuild the list of views after a sample (disks and adapters come and
 * go); keeps the selection on the same disk or adapter. */
void performance_refresh_items(void);
void performance_draw(struct gfx_surface *s, const struct layout *l);
bool performance_pointer(const struct layout *l, const struct input_event *e);
bool performance_key(const struct input_event *e);
/* The selected view's kind, and its words for the settings file. */
const char *performance_item_key(void);
void performance_select_key(const char *key);

/* ----------------------------------------------------- settings_page.c -- */

void settings_draw(struct gfx_surface *s, const struct layout *l);
bool settings_pointer(const struct layout *l, const struct input_event *e);
bool settings_key(const struct input_event *e);

/* -------------------------------------------------------------- menu.c -- */

/*
 * An in-window menu (menu.c): items with a check mark, a shortcut, a
 * submenu (one level), greyed out with a reason, or red ("danger": can't
 * be undone). It opens at a point, stays inside the window, and while it
 * is open takes all input. Choosing an item calls `chosen(action)`.
 */
#define MENU_ITEMS_MAX 16
struct menu_item {
    const char *label;              /* NULL: a separator line               */
    const char *shortcut;           /* "Del", shown on the right; NULL      */
    int         action;
    bool        enabled;
    bool        bold;               /* the default (Enter)                  */
    bool        checked;            /* a check mark in front                */
    bool        danger;             /* red: can't be undone                 */
    const struct menu_item *submenu;
    int         submenu_count;
    char        why[96];            /* disabled: why (shown as a hint)      */
};
typedef void (*menu_chosen)(int action);
void menu_show(int32_t x, int32_t y, const struct menu_item *items, int count,
               menu_chosen chosen);
bool menu_is_open(void);
void menu_close(void);
void menu_key(const struct input_event *e);
void menu_pointer(const struct input_event *e);
void menu_draw(struct gfx_surface *s);

/* The menus the app opens (main.c builds them). */
void open_process_menu(int32_t x, int32_t y);
void open_column_menu(int32_t x, int32_t y);
void open_graph_menu(int32_t x, int32_t y);

/* ----------------------------------------------------------- dialogs.c -- */

/* "End spin?" - and for a tree, every program in it. */
void dialog_confirm_end(int64_t pid, bool tree);
/* "Stop sessionk?" - for a critical or session service. */
void dialog_confirm_service(enum service_action a, const struct service_row *row);
/* "Add a startup app": a command line to type. */
void dialog_add_startup(void);
/* The Properties box of a program; it follows the program while open. */
void dialog_properties(int64_t pid);
bool dialog_is_open(void);
void dialog_close(void);
void dialog_draw(struct gfx_surface *s, const struct layout *l);
void dialog_key(const struct input_event *e);
void dialog_pointer(const struct layout *l, const struct input_event *e);
/* After a sample: the Properties box shows the new numbers. */
void dialog_refresh(void);
/* Everything the Properties box says about `pid`, as "Label: value"
 * lines (for Copy); returns the length, 0 if there is no such program. */
size_t process_summary_text(int64_t pid, char *out, size_t size);

#endif
