/*
 * selftest.c - `taskmgr --selftest`: checks the arithmetic in model.c with
 * deterministic, made-up samples, without a window.
 *
 * Every case here is one a real machine produces only rarely - a counter
 * wrapping around after years, a processor whose timer stalled, two
 * programs with exactly the same CPU use, a disk that came back and
 * counts from 0, memory figures read a moment apart that don't add up,
 * a parent loop in the process table - so it would otherwise go
 * untested until it showed nonsense on someone's screen.
 *
 * What is checked: the ring buffers, CPU deltas, rates and graph scales,
 * which graph sample is under the pointer, sorting and searching (all
 * the columns), each program's traffic rates (the Disk and Network
 * columns) and the JSON writer (`--json`: escaping, hostile names, a
 * buffer too small), the column chooser and its layout, process trees,
 * which menu items apply, the memory composition bar, every number
 * format; the Processes page's groups (whose is what, the grouped and
 * folded views, the kernel's line), the Services page's list built from
 * initk's answers (damaged ones too) and which buttons it offers, and the
 * startup apps' list (command lines, what may never start, writing it,
 * reading it back - hand-damaged entries included - and saving it). The exit code is
 * the number of failed checks (0 = all passed), and the kernel test suite
 * (src/proc/taskman_test.c) runs this.
 */
#include "taskmgr.h"
#include "golden.h"
#include "gfx/system.h"

static int failures;
static int checks;

#define CHECK(condition)                                                     \
    do {                                                                     \
        checks++;                                                            \
        if (!(condition)) {                                                  \
            failures++;                                                      \
            printf("taskmgr selftest: FAILED line %d: %s\n", __LINE__, #condition); \
        }                                                                    \
    } while (0)

#define CHECK_EQ(actual, expected)                                           \
    do {                                                                     \
        int64_t got_ = (int64_t)(actual), want_ = (int64_t)(expected);       \
        checks++;                                                            \
        if (got_ != want_) {                                                 \
            failures++;                                                      \
            printf("taskmgr selftest: FAILED line %d: %s = %ld, expected %ld\n", \
                   __LINE__, #actual, (long)got_, (long)want_);              \
        }                                                                    \
    } while (0)

#define CHECK_STR(actual, expected)                                          \
    do {                                                                     \
        checks++;                                                            \
        if (strcmp((actual), (expected)) != 0) {                             \
            failures++;                                                      \
            printf("taskmgr selftest: FAILED line %d: \"%s\", expected \"%s\"\n", \
                   __LINE__, (actual), (expected));                          \
        }                                                                    \
    } while (0)

/* ------------------------------------------------------------- rings -- */

static void test_ring(void)
{
    static struct ring r;
    ring_clear(&r);
    CHECK_EQ(r.count, 0);
    CHECK_EQ(ring_latest(&r), 0);
    CHECK_EQ(ring_get(&r, 0), 0);                   /* empty: nothing to read */

    ring_push(&r, 10);
    ring_push(&r, 20);
    CHECK_EQ(r.count, 2);
    CHECK_EQ(ring_get(&r, 0), 10);                  /* oldest first */
    CHECK_EQ(ring_get(&r, 1), 20);
    CHECK_EQ(ring_latest(&r), 20);
    CHECK_EQ(ring_get(&r, 2), 0);                   /* past the end */

    /* Over-full: the oldest values drop out, order is kept. */
    for (uint32_t i = 0; i < HISTORY_LENGTH + 5; i++)
        ring_push(&r, i);
    CHECK_EQ(r.count, HISTORY_LENGTH);
    CHECK_EQ(ring_get(&r, 0), 5);
    CHECK_EQ(ring_get(&r, HISTORY_LENGTH - 1), HISTORY_LENGTH + 4);
    CHECK_EQ(ring_latest(&r), HISTORY_LENGTH + 4);
    bool ordered = true;
    for (uint32_t i = 1; i < HISTORY_LENGTH; i++)
        if (ring_get(&r, i) != ring_get(&r, i - 1) + 1)
            ordered = false;
    CHECK(ordered);

    CHECK_EQ(ring_max(&r), HISTORY_LENGTH + 4);

    /* 64-bit values (bytes and bits per second) are kept whole: a 10
     * Gbit/s link and more must not wrap around on the graph. */
    ring_push(&r, 40000000000ull);
    CHECK(ring_latest(&r) == 40000000000ull);
    CHECK(ring_max(&r) == 40000000000ull);
    ring_clear(&r);
    CHECK_EQ(ring_max(&r), 0);

    /* A corrupted `next` can't make the ring write outside its array. */
    r.next = 1000;
    ring_push(&r, 7);
    CHECK(r.next < HISTORY_LENGTH);
}

/* ------------------------------------------------------ CPU counters -- */

static void test_cpu_delta(void)
{
    struct cpu_delta d;
    uint64_t max = cpu_max_ticks(1000, 1000);
    CHECK(max >= 2000);

    /* A normal second: 1000 ticks, 250 idle -> 75% busy. */
    CHECK_EQ(cpu_delta(5000, 4000, 6000, 4250, max, &d), CPU_DELTA_OK);
    CHECK_EQ(d.total, 1000);
    CHECK_EQ(d.idle, 250);
    CHECK_EQ(cpu_busy_permille(&d), 750);

    /* All idle, all busy. */
    CHECK_EQ(cpu_delta(0, 0, 1000, 1000, max, &d), CPU_DELTA_OK);
    CHECK_EQ(cpu_busy_permille(&d), 0);
    CHECK_EQ(cpu_delta(0, 0, 1000, 0, max, &d), CPU_DELTA_OK);
    CHECK_EQ(cpu_busy_permille(&d), PERMILLE_MAX);

    /* Rounding to the nearest tenth: 1/3 busy = 33.3%. */
    CHECK_EQ(cpu_delta(0, 0, 3, 2, max, &d), CPU_DELTA_OK);
    CHECK_EQ(cpu_busy_permille(&d), 333);

    /* Wrap-around: both counters pass UINT64_MAX in between. The
     * modular difference is still exactly 100 ticks, 40 of them idle. */
    CHECK_EQ(cpu_delta(UINT64_MAX - 49, UINT64_MAX - 9, 50, 30, max, &d), CPU_DELTA_OK);
    CHECK_EQ(d.total, 100);
    CHECK_EQ(d.idle, 40);
    CHECK_EQ(cpu_busy_permille(&d), 600);

    /* Zero delta: the counter didn't advance - no measurement (and
     * certainly no division by zero). */
    CHECK_EQ(cpu_delta(7000, 100, 7000, 100, max, &d), CPU_DELTA_STALE);

    /* A counter that went backwards (restarted) looks like a huge jump. */
    CHECK_EQ(cpu_delta(9000, 100, 50, 10, max, &d), CPU_DELTA_RESET);
    CHECK_EQ(cpu_delta(0, 0, max + 1, 0, max, &d), CPU_DELTA_RESET);

    /* Idle can't exceed total (a torn sample): clamped, 0% busy. */
    CHECK_EQ(cpu_delta(0, 0, 100, 120, max, &d), CPU_DELTA_OK);
    CHECK_EQ(d.idle, 100);
    CHECK_EQ(cpu_busy_permille(&d), 0);
    struct cpu_delta odd = { .total = 0, .idle = 5 };
    CHECK_EQ(cpu_busy_permille(&odd), 0);

    /* Rate 0 is nonsense: treated as 1000/s, not "nothing is plausible". */
    CHECK(cpu_max_ticks(1000, 0) >= 2000);
}

static void test_process_cpu(void)
{
    /* One program busy on one of four processors for the whole second. */
    CHECK_EQ(process_cpu_permille(1000, 1000, 4), 250);
    CHECK_EQ(process_cpu_permille(500, 1000, 1), 500);
    CHECK_EQ(process_cpu_permille(0, 1000, 4), 0);
    /* No interval, no processors: 0, never a division by zero. */
    CHECK_EQ(process_cpu_permille(100, 0, 4), 0);
    CHECK_EQ(process_cpu_permille(100, 1000, 0), 0);
    /* A little more than possible (whole ticks): clamped to 100%. */
    CHECK_EQ(process_cpu_permille(1010, 1000, 1), PERMILLE_MAX);
    CHECK_EQ(process_cpu_permille(UINT64_MAX, 1000, 1), PERMILLE_MAX);

    /* Pairing samples by pid. */
    static struct proc_row old[3], now[4];
    memset(old, 0, sizeof old);
    memset(now, 0, sizeof now);
    old[0].pid = 1; old[0].cpu_time_ms = 100;
    old[1].pid = 3; old[1].cpu_time_ms = 500;
    old[2].pid = 4; old[2].cpu_time_ms = 900;      /* gone by now */
    now[0].pid = 1; now[0].cpu_time_ms = 600;      /* +500 ms */
    now[1].pid = 2; now[1].cpu_time_ms = 200;      /* new: all 200 ms count */
    now[2].pid = 3; now[2].cpu_time_ms = 500;      /* idle */
    now[3].pid = 5; now[3].cpu_time_ms = 50; now[3].finished = true;
    rows_compute_cpu(now, 4, old, 3, 1000, 1);
    CHECK_EQ(now[0].cpu_permille, 500);
    CHECK_EQ(now[1].cpu_permille, 200);
    CHECK_EQ(now[2].cpu_permille, 0);
    CHECK_EQ(now[3].cpu_permille, 0);               /* ended: uses nothing */
    /* A counter that went down (impossible, but): 0, not a huge number. */
    old[0].cpu_time_ms = 10000;
    rows_compute_cpu(now, 4, old, 3, 1000, 1);
    CHECK_EQ(now[0].cpu_permille, 0);
    /* No previous sample: no interval, all 0. */
    now[0].cpu_permille = 77;
    rows_compute_cpu(now, 4, NULL, 0, 1000, 1);
    CHECK_EQ(now[0].cpu_permille, 0);
}

/* ----------------------------------------------------- sort and filter -- */

static void make_row(struct proc_row *r, int64_t pid, const char *name, uint32_t cpu,
                     uint64_t memory)
{
    memset(r, 0, sizeof *r);
    r->pid = pid;
    strlcpy(r->name, name, sizeof r->name);
    r->cpu_permille = cpu;
    r->memory_bytes = memory;
    r->threads = 1;
}

static void test_sorting(void)
{
    static struct proc_row rows[6];
    make_row(&rows[0], 1, "desktop", 20, 4000);
    make_row(&rows[1], 2, "spin", 0, 1000);
    make_row(&rows[2], 3, "Notepad", 0, 3000);
    make_row(&rows[3], 4, "args", 500, 1000);
    make_row(&rows[4], 5, "taskmgr", 0, 2000);
    make_row(&rows[5], 6, "desktop", 0, 4000);
    static uint16_t view[PROCESS_LIST_MAX];

    /* By CPU, ascending: the three idle rows keep their pid order. */
    size_t n = build_view(rows, 6, "", COLUMN_CPU, false, view);
    CHECK_EQ(n, 6);
    CHECK_EQ(rows[view[0]].pid, 2);
    CHECK_EQ(rows[view[1]].pid, 3);
    CHECK_EQ(rows[view[2]].pid, 5);
    CHECK_EQ(rows[view[3]].pid, 6);
    CHECK_EQ(rows[view[4]].pid, 1);
    CHECK_EQ(rows[view[5]].pid, 4);

    /* Descending: the busiest first - and the ties STILL in pid order
     * (a reversed stable sort would put 6, 5, 3, 2). */
    n = build_view(rows, 6, "", COLUMN_CPU, true, view);
    CHECK_EQ(rows[view[0]].pid, 4);
    CHECK_EQ(rows[view[1]].pid, 1);
    CHECK_EQ(rows[view[2]].pid, 2);
    CHECK_EQ(rows[view[3]].pid, 3);
    CHECK_EQ(rows[view[4]].pid, 5);
    CHECK_EQ(rows[view[5]].pid, 6);

    /* Sorting the same data twice gives the same order (no flicker). */
    static uint16_t again[PROCESS_LIST_MAX];
    build_view(rows, 6, "", COLUMN_CPU, true, again);
    CHECK(memcmp(view, again, 6 * sizeof view[0]) == 0);

    /* By name, ignoring case: args, desktop(1), desktop(6), Notepad, ... */
    n = build_view(rows, 6, "", COLUMN_NAME, false, view);
    CHECK_EQ(rows[view[0]].pid, 4);
    CHECK_EQ(rows[view[1]].pid, 1);
    CHECK_EQ(rows[view[2]].pid, 6);
    CHECK_EQ(rows[view[3]].pid, 3);
    CHECK_EQ(rows[view[4]].pid, 2);
    CHECK_EQ(rows[view[5]].pid, 5);

    /* By memory, descending: the two 4000s in pid order. */
    build_view(rows, 6, "", COLUMN_MEMORY, true, view);
    CHECK_EQ(rows[view[0]].pid, 1);
    CHECK_EQ(rows[view[1]].pid, 6);
    CHECK_EQ(rows[view[5]].pid, 4);                 /* 1000s: 2 then 4 */
    CHECK_EQ(rows[view[4]].pid, 2);

    /* Status: running before ended. */
    rows[1].finished = true;
    rows[1].exit_code = EXIT_KILLED;
    build_view(rows, 6, "", COLUMN_STATUS, false, view);
    CHECK_EQ(rows[view[5]].pid, 2);
    CHECK(row_compare(&rows[0], &rows[0], COLUMN_PID) == 0);
    CHECK(row_compare(&rows[0], &rows[1], COLUMN_PID) < 0);
    rows[1].finished = false;
}

static void test_filter(void)
{
    static struct proc_row rows[4];
    make_row(&rows[0], 7, "desktop", 0, 0);
    make_row(&rows[1], 12, "TaskMgr", 0, 0);
    make_row(&rows[2], 120, "spin", 0, 0);
    make_row(&rows[3], 31, "notepad", 0, 0);
    static uint16_t view[PROCESS_LIST_MAX];

    CHECK(row_matches(&rows[0], ""));               /* empty: everything */
    CHECK(row_matches(&rows[1], "task"));           /* ignoring case */
    CHECK(row_matches(&rows[1], "MGR"));
    CHECK(row_matches(&rows[0], "top"));            /* anywhere in the name */
    CHECK(!row_matches(&rows[0], "desktops"));      /* longer than the name */
    CHECK(row_matches(&rows[2], "12"));             /* pid 120 starts with 12 */
    CHECK(!row_matches(&rows[3], "1"));             /* pid 31: only a prefix counts */

    CHECK_EQ(build_view(rows, 4, "12", COLUMN_PID, false, view), 2);
    CHECK_EQ(rows[view[0]].pid, 12);
    CHECK_EQ(rows[view[1]].pid, 120);
    CHECK_EQ(build_view(rows, 4, "zzz", COLUMN_NAME, false, view), 0);
    CHECK_EQ(build_view(rows, 4, "", COLUMN_NAME, false, view), 4);
    CHECK_EQ(build_view(rows, 4, "p", COLUMN_NAME, false, view), 3);  /* desktop, spin, notepad */

    /* The file's path matches too, once the kernel told it. */
    static struct proc_extra extra = { .pid = 120, .known = true, .path = "/disk/tools/spin" };
    rows[2].extra = &extra;
    CHECK(row_matches(&rows[2], "/DISK"));
    CHECK(row_matches(&rows[2], "tools"));
    CHECK(!row_matches(&rows[0], "tools"));
    extra.known = false;                            /* not told: not matched */
    CHECK(!row_matches(&rows[2], "tools"));
    rows[2].extra = NULL;
    /* A filter longer than FILTER_MAX is only read up to it. */
    char long_filter[FILTER_MAX + 20];
    memset(long_filter, 'a', sizeof long_filter - 1);
    long_filter[sizeof long_filter - 1] = '\0';
    CHECK(!row_matches(&rows[0], long_filter));
}

static void test_sort_new_columns(void)
{
    static struct proc_row rows[3];
    static struct proc_extra extras[3] = {
        { .pid = 1, .known = true, .path = "/bin/zeta", .command_line = "zeta" },
        { .pid = 2, .known = true, .path = "/bin/alpha", .command_line = "alpha -x" },
        { .pid = 3, .known = false },
    };
    make_row(&rows[0], 1, "a", 0, 0);
    make_row(&rows[1], 2, "b", 0, 0);
    make_row(&rows[2], 3, "c", 0, 0);
    for (int i = 0; i < 3; i++)
        rows[i].extra = &extras[i];
    rows[0].cpu_time_ms = 500;
    rows[1].cpu_time_ms = 100;
    rows[2].cpu_time_ms = 300;
    rows[0].start_ms = 30;
    rows[1].start_ms = 10;
    rows[2].start_ms = 20;
    rows[0].user = "root";
    rows[1].user = "alice";
    rows[2].user = NULL;
    rows[1].parent_pid = 1;
    rows[2].parent_pid = 1;
    static uint16_t view[PROCESS_LIST_MAX];
    build_view(rows, 3, "", COLUMN_CPU_TIME, true, view);
    CHECK_EQ(rows[view[0]].pid, 1);
    CHECK_EQ(rows[view[2]].pid, 2);
    build_view(rows, 3, "", COLUMN_STARTED, false, view);
    CHECK_EQ(rows[view[0]].pid, 2);
    CHECK_EQ(rows[view[2]].pid, 1);
    build_view(rows, 3, "", COLUMN_PATH, false, view);
    CHECK_EQ(rows[view[0]].pid, 3);                 /* unknown sorts as "" */
    CHECK_EQ(rows[view[1]].pid, 2);
    build_view(rows, 3, "", COLUMN_USER, false, view);
    CHECK_EQ(rows[view[0]].pid, 3);                 /* NULL user: "" */
    CHECK_EQ(rows[view[1]].pid, 2);
    build_view(rows, 3, "", COLUMN_COMMAND, false, view);
    CHECK_EQ(rows[view[1]].pid, 2);
    build_view(rows, 3, "", COLUMN_PARENT, false, view);
    CHECK_EQ(rows[view[0]].pid, 1);
    CHECK_EQ(rows[view[1]].pid, 2);                 /* tie: pid order */
}


/* ------------------------------------------------ rates and graphs -- */

static void test_rates(void)
{
    /* 12,000 bytes more after one second: 12,000 a second. */
    CHECK_EQ(counter_rate(1000, 13000, 1000), 12000);
    /* Over half a second it is twice as fast; rounded to the nearest. */
    CHECK_EQ(counter_rate(0, 500, 500), 1000);
    CHECK_EQ(counter_rate(0, 1, 3000), 0);          /* 0.33/s rounds to 0 */
    CHECK_EQ(counter_rate(0, 2, 3000), 1);          /* 0.67/s rounds to 1 */
    /* No interval, or a counter that went down (a device came back):
     * 0 - a new baseline, never 2^64 a second. */
    CHECK_EQ(counter_rate(5, 10, 0), 0);
    CHECK_EQ(counter_rate(10, 5, 1000), 0);
    /* Huge counters don't overflow in the arithmetic. */
    CHECK(counter_rate(0, UINT64_MAX / 10, 1000) > 0);
    CHECK(counter_rate(0, UINT64_MAX, 1000) == UINT64_MAX / 1000 * 1000);
}

static void test_graph_scale(void)
{
    /* The next 1-2-5 step at or above the largest value. */
    CHECK_EQ(graph_scale(0, 0), 1);                 /* never 0: no division by 0 */
    CHECK_EQ(graph_scale(1, 0), 1);
    CHECK_EQ(graph_scale(3, 0), 5);
    CHECK_EQ(graph_scale(7, 0), 10);
    CHECK_EQ(graph_scale(10, 0), 10);
    CHECK_EQ(graph_scale(11, 0), 20);
    CHECK_EQ(graph_scale(120000, 0), 200000);
    CHECK_EQ(graph_scale(499999, 0), 500000);
    /* The floor: a quiet link shows a flat line, not noise at full height. */
    CHECK_EQ(graph_scale(12, 10000), 10000);
    CHECK_EQ(graph_scale(15000, 10000), 20000);
    /* Astronomical: no overflow, and still at least the value. */
    CHECK(graph_scale(UINT64_MAX, 0) >= UINT64_MAX / 2);

    /* Which sample is under the pointer. A 60-sample graph 591 px wide
     * puts samples 10 px apart, the newest at the last pixel (x = 590). */
    CHECK_EQ(graph_index_at(590, 0, 591, 60), 59);  /* the newest */
    CHECK_EQ(graph_index_at(586, 0, 591, 60), 59);  /* nearest is the newest */
    CHECK_EQ(graph_index_at(584, 0, 591, 60), 58);
    CHECK_EQ(graph_index_at(0, 0, 591, 60), 0);     /* the oldest, at the left */
    CHECK_EQ(graph_index_at(-1, 0, 591, 60), -1);   /* outside */
    CHECK_EQ(graph_index_at(591, 0, 591, 60), -1);
    /* Only 10 samples so far: they fill the right sixth of the graph. */
    CHECK_EQ(graph_index_at(590, 0, 591, 10), 9);
    CHECK_EQ(graph_index_at(500, 0, 591, 10), 0);
    CHECK_EQ(graph_index_at(400, 0, 591, 10), -1);  /* left of the oldest */
    /* Offsets and nonsense. */
    CHECK_EQ(graph_index_at(1100, 510, 591, 60), 59);
    CHECK_EQ(graph_index_at(5, 0, 591, 0), -1);     /* empty */
    CHECK_EQ(graph_index_at(0, 0, 1, 60), -1);      /* too narrow */
    CHECK_EQ(graph_index_at(590, 0, 591, 5000), 59);/* count clamped */
}

/* ------------------------------------------------------------ columns -- */

static void test_columns(void)
{
    uint32_t def = columns_default();
    CHECK(def & COLUMN_BIT(COLUMN_NAME));
    CHECK(def & COLUMN_BIT(COLUMN_CPU));
    CHECK(def & COLUMN_BIT(COLUMN_MEMORY));
    CHECK(!(def & COLUMN_BIT(COLUMN_COMMAND)));
    /* Every column has a heading and a unique settings word. */
    bool unique = true;
    for (int a = 0; a < COLUMN_COUNT; a++)
        for (int b = a + 1; b < COLUMN_COUNT; b++)
            if (strcmp(column_info[a].key, column_info[b].key) == 0)
                unique = false;
    CHECK(unique);

    /* Words <-> bits, both ways; unknown words ignored; Name always. */
    const char *words[] = { "cpu", "nonsense", "path", NULL };
    uint32_t shown = columns_from_words(words, 4);
    CHECK_EQ(shown, COLUMN_BIT(COLUMN_NAME) | COLUMN_BIT(COLUMN_CPU) | COLUMN_BIT(COLUMN_PATH));
    const char *out[COLUMN_COUNT];
    size_t n = columns_to_words(shown, out, COLUMN_COUNT);
    CHECK_EQ(n, 3);
    CHECK_STR(out[0], "name");
    CHECK_STR(out[1], "cpu");
    CHECK_STR(out[2], "path");
    CHECK_EQ(columns_to_words(COLUMNS_ALL, out, 2), 2);     /* max respected */
    CHECK_EQ(columns_from_words(out, 0), COLUMN_BIT(COLUMN_NAME));

    /* Layout: wide enough for all chosen ones -> they add up exactly. */
    int32_t w[COLUMN_COUNT];
    columns_layout(def, NULL, 900, w);
    int32_t sum = 0;
    bool chosen_shown = true;
    for (int c = 0; c < COLUMN_COUNT; c++) {
        sum += w[c];
        if (((def >> c) & 1) ? w[c] <= 0 : w[c] != 0)
            chosen_shown = false;
    }
    CHECK(chosen_shown);
    CHECK_EQ(sum, 900);
    CHECK(w[COLUMN_NAME] >= NAME_MIN_WIDTH && w[COLUMN_NAME] <= NAME_MAX_WIDTH);
    /* Very wide: Name stops at its maximum, the rest share the extra. */
    columns_layout(def, NULL, 3000, w);
    CHECK_EQ(w[COLUMN_NAME], NAME_MAX_WIDTH);
    sum = 0;
    for (int c = 0; c < COLUMN_COUNT; c++)
        sum += w[c];
    CHECK_EQ(sum, 3000);
    CHECK(w[COLUMN_PID] > column_info[COLUMN_PID].width);
    /* Narrow: the lowest priority columns go first; CPU and Memory stay,
     * Name keeps its minimum. */
    columns_layout(COLUMNS_ALL, NULL, 420, w);
    CHECK(w[COLUMN_NAME] >= NAME_MIN_WIDTH);
    CHECK(w[COLUMN_CPU] > 0);
    CHECK(w[COLUMN_MEMORY] > 0);
    CHECK_EQ(w[COLUMN_COMMAND], 0);
    CHECK_EQ(w[COLUMN_PATH], 0);
    sum = 0;
    for (int c = 0; c < COLUMN_COUNT; c++)
        sum += w[c];
    CHECK_EQ(sum, 420);
    /* Hopelessly narrow: only Name, never negative. */
    columns_layout(COLUMNS_ALL, NULL, 40, w);
    CHECK_EQ(w[COLUMN_NAME], 40);
    CHECK_EQ(w[COLUMN_CPU], 0);
    columns_layout(COLUMNS_ALL, NULL, -5, w);
    CHECK(w[COLUMN_NAME] >= 0);
    /* Name is added even when not asked for. */
    columns_layout(COLUMN_BIT(COLUMN_PID), NULL, 500, w);
    CHECK(w[COLUMN_NAME] > 0);
    /* K583: at 150% text every column and Name's limits grow by half;
     * at 100% it is columns_layout to the point. */
    int32_t same[COLUMN_COUNT];
    columns_layout(def, NULL, 900, w);
    columns_layout_sized(def, NULL, 900, 100, same);
    CHECK(memcmp(w, same, sizeof w) == 0);
    columns_layout_sized(def, NULL, 1200, 150, same);     /* the others: 897 */
    CHECK_EQ(same[COLUMN_PID], 96);
    CHECK_EQ(same[COLUMN_STATUS], 195);
    CHECK_EQ(same[COLUMN_NAME], 303);
    columns_layout_sized(def, NULL, 3000, 150, same);
    CHECK_EQ(same[COLUMN_NAME], 450);               /* its maximum, grown */
    int32_t total = 0;
    for (int c = 0; c < COLUMN_COUNT; c++)
        total += same[c];
    CHECK_EQ(total, 3000);
    /* narrow: lower priorities leave sooner than at 100% */
    columns_layout_sized(def, NULL, 700, 150, same);
    columns_layout(def, NULL, 700, w);
    int shown_big = 0, shown_small = 0;
    for (int c = 0; c < COLUMN_COUNT; c++) {
        shown_big += same[c] > 0;
        shown_small += w[c] > 0;
    }
    CHECK(shown_big < shown_small);
    /* Both at once: at 150% a column the person sized keeps their width
     * while the defaults grow (K538 with K583). */
    int32_t one[COLUMN_COUNT] = { 0 };
    one[COLUMN_CPU] = 100;
    columns_layout_sized(def, one, 1200, 150, same);
    CHECK_EQ(same[COLUMN_CPU], 100);
    CHECK_EQ(same[COLUMN_PID], 96);
    total = 0;
    for (int c = 0; c < COLUMN_COUNT; c++)
        total += same[c];
    CHECK_EQ(total, 1200);
    /* The person's widths (K538): a sized column keeps its width, Name
     * still takes what is left, the table still ends at the right edge. */
    int32_t person[COLUMN_COUNT] = { 0 };
    person[COLUMN_CPU] = 160;
    columns_layout(def, person, 900, w);
    sum = 0;
    for (int c = 0; c < COLUMN_COUNT; c++)
        sum += w[c];
    CHECK_EQ(w[COLUMN_CPU], 160);
    CHECK_EQ(sum, 900);
    /* Wide: the extra goes to the columns the person didn't size. */
    columns_layout(def, person, 3000, w);
    CHECK_EQ(w[COLUMN_CPU], 160);
    CHECK(w[COLUMN_MEMORY] > column_info[COLUMN_MEMORY].width);
    /* Name sized too, and every other column: the leftovers to the last. */
    int32_t all[COLUMN_COUNT];
    for (int c = 0; c < COLUMN_COUNT; c++)
        all[c] = c == COLUMN_NAME ? 200 : 70;
    columns_layout(def, all, 2000, w);
    sum = 0;
    int last = 0;
    for (int c = 0; c < COLUMN_COUNT; c++) {
        sum += w[c];
        if (w[c] > 0)
            last = c;
    }
    CHECK_EQ(w[COLUMN_NAME], 200);
    CHECK_EQ(w[COLUMN_PID], 70);
    CHECK_EQ(sum, 2000);
    CHECK(w[last] > 70);
    /* Narrow: a sized column still drops by priority. */
    person[COLUMN_PRIORITY] = 400;
    columns_layout(def, person, 500, w);
    CHECK_EQ(w[COLUMN_PRIORITY], 0);
    /* Bounds and the settings words. */
    CHECK_EQ(column_width_clamp(COLUMN_CPU, 3), COLUMN_MIN_WIDTH);
    CHECK_EQ(column_width_clamp(COLUMN_NAME, 3), NAME_MIN_WIDTH);
    CHECK_EQ(column_width_clamp(COLUMN_CPU, 1 << 30), COLUMN_MAX_WIDTH);
    char texts[COLUMN_COUNT][24];
    int32_t back[COLUMN_COUNT];
    person[COLUMN_PRIORITY] = 0;
    person[COLUMN_NAME] = 240;
    size_t wn = columns_widths_to_words(person, texts, COLUMN_COUNT);
    CHECK_EQ(wn, 2);
    CHECK_STR(texts[0], "name:240");
    CHECK_STR(texts[1], "cpu:160");
    const char *word_list[6] = { texts[0], texts[1], "cpu:x", "memory:5", "nosuch:90",
                                 "threads:99999999" };
    columns_widths_from_words(word_list, 6, back);
    CHECK_EQ(back[COLUMN_NAME], 240);
    CHECK_EQ(back[COLUMN_CPU], 160);
    CHECK_EQ(back[COLUMN_MEMORY], 0);           /* under its minimum: ignored */
    CHECK_EQ(back[COLUMN_THREADS], 0);          /* too big: ignored */
}

/* -------------------------------------------------------- process tree -- */

static void test_process_tree(void)
{
    /*   1 desktop
     *   +- 2 terminal
     *   |  +- 4 shell
     *   |     +- 6 spin
     *   +- 3 taskmgr
     *   5 (ended, child of 2)     7 (its parent 99 is gone) */
    static struct proc_row rows[7];
    make_row(&rows[0], 1, "desktop", 0, 0);
    make_row(&rows[1], 2, "terminal", 0, 0);   rows[1].parent_pid = 1;
    make_row(&rows[2], 3, "taskmgr", 0, 0);    rows[2].parent_pid = 1;
    make_row(&rows[3], 4, "shell", 0, 0);      rows[3].parent_pid = 2;
    make_row(&rows[4], 5, "old", 0, 0);        rows[4].parent_pid = 2;
    rows[4].finished = true;
    make_row(&rows[5], 6, "spin", 0, 0);       rows[5].parent_pid = 4;
    make_row(&rows[6], 7, "orphan", 0, 0);     rows[6].parent_pid = 99;
    int64_t out[16];

    /* The terminal's tree: children before parents, itself last, the
     * ended program left out. */
    size_t n = process_tree(rows, 7, 2, out, 16);
    CHECK_EQ(n, 3);
    CHECK_EQ(out[n - 1], 2);
    int pos4 = -1, pos6 = -1;
    for (size_t i = 0; i < n; i++) {
        if (out[i] == 4)
            pos4 = (int)i;
        if (out[i] == 6)
            pos6 = (int)i;
    }
    CHECK(pos6 >= 0 && pos4 > pos6);                /* spin before its shell */
    /* The whole desktop. */
    n = process_tree(rows, 7, 1, out, 16);
    CHECK_EQ(n, 5);
    CHECK_EQ(out[4], 1);
    /* A leaf: just itself. Not running, or not there: nothing. */
    CHECK_EQ(process_tree(rows, 7, 6, out, 16), 1);
    CHECK_EQ(out[0], 6);
    CHECK_EQ(process_tree(rows, 7, 5, out, 16), 0);
    CHECK_EQ(process_tree(rows, 7, 42, out, 16), 0);
    CHECK_EQ(process_tree(rows, 7, 1, out, 0), 0);
    /* `max` is respected. */
    CHECK_EQ(process_tree(rows, 7, 1, out, 2), 2);
    /* A parent loop (impossible, but the data comes from outside): each
     * program once, and it ends. */
    rows[0].parent_pid = 6;
    n = process_tree(rows, 7, 1, out, 16);
    CHECK_EQ(n, 5);
    /* Its own parent. */
    rows[6].parent_pid = 7;
    CHECK_EQ(process_tree(rows, 7, 7, out, 16), 1);
}

/* ------------------------------------------------------------ actions -- */

static void test_actions(void)
{
    char why[96];
    struct action_context c;
    memset(&c, 0, sizeof c);
    /* Nothing selected: nothing applies, with a reason. */
    bool none = true;
    for (int a = 0; a < ACT_COUNT; a++)
        if (action_allowed((enum proc_action)a, &c, why, sizeof why))
            none = false;
    CHECK(none);
    CHECK(why[0] != '\0');

    c.has_row = true;
    c.can_launch = true;
    c.has_path = true;
    c.has_command_line = true;
    CHECK(action_allowed(ACT_END_TASK, &c, why, sizeof why));
    CHECK_STR(why, "");
    /* No children: no tree to end. */
    CHECK(!action_allowed(ACT_END_TREE, &c, why, sizeof why));
    c.running_children = 2;
    CHECK(action_allowed(ACT_END_TREE, &c, why, sizeof why));
    CHECK(action_allowed(ACT_OPEN_LOCATION, &c, why, sizeof why));
    CHECK(action_allowed(ACT_PROPERTIES, &c, NULL, 0));     /* NULL why is fine */
    /* Ourselves: End closes the Task Manager - allowed. */
    c.is_self = true;
    CHECK(action_allowed(ACT_END_TASK, &c, why, sizeof why));
    c.is_self = false;
    /* Ended: can't end again, but can still be looked at and copied. */
    c.finished = true;
    CHECK(!action_allowed(ACT_END_TASK, &c, why, sizeof why));
    CHECK(!action_allowed(ACT_END_TREE, &c, why, sizeof why));
    CHECK(action_allowed(ACT_PROPERTIES, &c, why, sizeof why));
    CHECK(action_allowed(ACT_COPY_PID, &c, why, sizeof why));
    /* Without the desktop, Files can't be opened. */
    c.can_launch = false;
    CHECK(!action_allowed(ACT_OPEN_LOCATION, &c, why, sizeof why));
    /* Unknown file and command line. */
    c.has_path = c.has_command_line = false;
    CHECK(!action_allowed(ACT_COPY_PATH, &c, why, sizeof why));
    CHECK(!action_allowed(ACT_COPY_COMMAND, &c, why, sizeof why));
    CHECK(action_allowed(ACT_COPY_NAME, &c, why, sizeof why));
    /* A tiny buffer for the reason is cut, never overflowed. */
    char tiny[4] = "xyz";
    CHECK(!action_allowed(ACT_COPY_PATH, &c, tiny, sizeof tiny));
    CHECK_EQ(strlen(tiny), 3);
    CHECK(!action_allowed(ACT_COUNT, &c, why, sizeof why));

    /* Audit 17 M3, L1: End names the kernel's rule the window can see -
     * process 1, a service (initk stops those: Go to service), another
     * user's - before anything is asked. */
    memset(&c, 0, sizeof c);
    c.has_row = true;
    c.running_children = 1;
    c.is_init = true;
    CHECK(!action_allowed(ACT_END_TASK, &c, why, sizeof why));
    CHECK(strstr(why, "Process 1") != NULL);
    CHECK(!action_allowed(ACT_END_TREE, &c, why, sizeof why));
    CHECK(!action_allowed(ACT_GO_TO_SERVICE, &c, why, sizeof why));
    c.is_init = false;
    c.is_service = true;
    CHECK(!action_allowed(ACT_END_TASK, &c, why, sizeof why));
    CHECK(strstr(why, "system service") != NULL);
    CHECK(!action_allowed(ACT_END_TREE, &c, why, sizeof why));
    CHECK(action_allowed(ACT_GO_TO_SERVICE, &c, why, sizeof why));
    c.is_service = false;
    c.not_ours = true;
    CHECK(!action_allowed(ACT_END_TASK, &c, why, sizeof why));
    CHECK_STR(why, "It belongs to another user: only root may end it");
    CHECK(!action_allowed(ACT_END_TREE, &c, why, sizeof why));
    c.not_ours = false;
    CHECK(action_allowed(ACT_END_TASK, &c, why, sizeof why));
    CHECK(action_allowed(ACT_END_TREE, &c, why, sizeof why));

    /* Switch to / Close window (K121): only with a window in the list. */
    memset(&c, 0, sizeof c);
    c.has_row = true;
    CHECK(!action_allowed(ACT_SWITCH_TO, &c, why, sizeof why));
    CHECK_STR(why, "It has no window");
    CHECK(!action_allowed(ACT_CLOSE_WINDOW, &c, why, sizeof why));
    c.window = 7;
    CHECK(action_allowed(ACT_SWITCH_TO, &c, why, sizeof why));
    CHECK(action_allowed(ACT_CLOSE_WINDOW, &c, why, sizeof why));
    c.is_self = true;                   /* our own: switch yes, close via End */
    CHECK(action_allowed(ACT_SWITCH_TO, &c, why, sizeof why));
    CHECK(!action_allowed(ACT_CLOSE_WINDOW, &c, why, sizeof why));
    c.is_self = false;
    c.finished = true;
    CHECK(!action_allowed(ACT_SWITCH_TO, &c, why, sizeof why));
    CHECK_STR(why, "It has already ended");

    /* Suspend, resume, priorities: the kernel's rules (sys_sched). */
    memset(&c, 0, sizeof c);
    c.has_row = true;
    c.priority = PRIORITY_NORMAL;
    CHECK(action_allowed(ACT_SUSPEND, &c, why, sizeof why));
    CHECK(!action_allowed(ACT_RESUME, &c, why, sizeof why));
    CHECK(action_allowed(ACT_PRIORITY_LOW, &c, why, sizeof why));
    CHECK(!action_allowed(ACT_PRIORITY_HIGH, &c, why, sizeof why));    /* not root */
    c.we_are_root = true;
    CHECK(action_allowed(ACT_PRIORITY_HIGH, &c, why, sizeof why));
    c.suspended = true;
    CHECK(!action_allowed(ACT_SUSPEND, &c, why, sizeof why));
    CHECK(action_allowed(ACT_RESUME, &c, why, sizeof why));
    c.suspended = false;
    c.is_self = true;
    CHECK(!action_allowed(ACT_SUSPEND, &c, why, sizeof why));
    c.is_self = false;
    c.is_ancestor = true;
    CHECK(!action_allowed(ACT_SUSPEND, &c, why, sizeof why));
    CHECK(action_allowed(ACT_PRIORITY_IDLE, &c, why, sizeof why));
    c.is_ancestor = false;
    c.not_ours = true;
    CHECK(!action_allowed(ACT_PRIORITY_LOW, &c, why, sizeof why));
    CHECK(!action_allowed(ACT_SUSPEND, &c, why, sizeof why));
    c.not_ours = false;
    c.finished = true;
    CHECK(!action_allowed(ACT_PRIORITY_NORMAL, &c, why, sizeof why));
    CHECK_STR(priority_name(PRIORITY_IDLE), "Idle");
    CHECK_STR(priority_name(9), "?");
}

/* K835: the memory bands' names and words, the band in STATS_PROCESS's
 * flags, which moves are offered and why not, the kernel's refusals in
 * words (each naming its rule), and sorting by band. */
static void test_bands(void)
{
    CHECK_STR(band_name(MEMORY_BAND_SYSTEM), "System");
    CHECK_STR(band_name(MEMORY_BAND_FRONT), "In front");
    CHECK_STR(band_name(MEMORY_BAND_APPS), "Apps");
    CHECK_STR(band_name(MEMORY_BAND_BACKGROUND), "Background");
    CHECK_STR(band_name(4), "?");
    CHECK_STR(band_key(MEMORY_BAND_SYSTEM), "system");
    CHECK_STR(band_key(MEMORY_BAND_FRONT), "front");
    CHECK_STR(band_key(MEMORY_BAND_APPS), "apps");
    CHECK_STR(band_key(MEMORY_BAND_BACKGROUND), "background");
    CHECK_STR(band_key(17), "");
    /* bits 8-9, whatever the other flags say */
    CHECK_EQ(band_from_detail_flags(PROCESS_DETAIL_AGENT | PROCESS_DETAIL_SYSTEM), 0u);
    CHECK_EQ(band_from_detail_flags(0xFFFFFCFFu | (MEMORY_BAND_BACKGROUND << 8)),
             MEMORY_BAND_BACKGROUND);
    CHECK_EQ(band_from_detail_flags(MEMORY_BAND_FRONT << PROCESS_DETAIL_BAND_SHIFT),
             MEMORY_BAND_FRONT);

    char why[192];
    struct band_context c = { .known = true, .now = MEMORY_BAND_APPS };
    CHECK(band_move_allowed(&c, MEMORY_BAND_BACKGROUND, why, sizeof why));
    CHECK(!band_move_allowed(&c, MEMORY_BAND_APPS, why, sizeof why));
    CHECK_STR(why, "It is in Apps already");
    CHECK(!band_move_allowed(&c, MEMORY_BAND_FRONT, why, sizeof why));
    CHECK_STR(why, "Only Apps and Background can be chosen");
    CHECK(!band_move_allowed(&c, MEMORY_BAND_SYSTEM, why, sizeof why));
    c.by_agent = true;                  /* an agent lowers, never raises */
    CHECK(band_move_allowed(&c, MEMORY_BAND_BACKGROUND, why, sizeof why));
    c.now = MEMORY_BAND_BACKGROUND;
    CHECK(!band_move_allowed(&c, MEMORY_BAND_APPS, why, sizeof why));
    CHECK(strncmp(why, "An agent can only move programs into Background", 47) == 0);
    c.by_agent = false;
    CHECK(band_move_allowed(&c, MEMORY_BAND_APPS, why, sizeof why));
    c.not_ours = true;
    CHECK(!band_move_allowed(&c, MEMORY_BAND_APPS, why, sizeof why));
    CHECK_STR(why, "Only its owner or root can change this");
    c.not_ours = false;
    c.now = MEMORY_BAND_SYSTEM;         /* System and In front: no change */
    CHECK(!band_move_allowed(&c, MEMORY_BAND_BACKGROUND, why, sizeof why));
    CHECK(strstr(why, "service") != NULL);
    c.now = MEMORY_BAND_FRONT;
    CHECK(!band_move_allowed(&c, MEMORY_BAND_BACKGROUND, why, sizeof why));
    CHECK(strstr(why, "in front") != NULL);
    c.now = MEMORY_BAND_APPS;
    c.finished = true;
    CHECK(!band_move_allowed(&c, MEMORY_BAND_BACKGROUND, why, sizeof why));
    CHECK_STR(why, "It has already ended");
    c.finished = false;
    c.known = false;
    CHECK(!band_move_allowed(&c, MEMORY_BAND_BACKGROUND, why, sizeof why));
    CHECK_STR(why, "Its memory band is not known");
    CHECK(!band_move_allowed(&c, MEMORY_BAND_BACKGROUND, NULL, 0));    /* NULL why */

    band_error_text(-EPERM, MEMORY_BAND_APPS, why, sizeof why);
    CHECK(strncmp(why, "Only its owner or root", 22) == 0);
    CHECK(strstr(why, "an agent only its own programs") != NULL);
    CHECK(strstr(why, "a service's band never changes") != NULL);
    band_error_text(-EACCES, MEMORY_BAND_APPS, why, sizeof why);
    CHECK(strncmp(why, "An agent can only move programs into Background", 47) == 0);
    band_error_text(-ESRCH, MEMORY_BAND_BACKGROUND, why, sizeof why);
    CHECK_STR(why, "It is no longer running");
    band_error_text(-EINVAL, MEMORY_BAND_FRONT, why, sizeof why);
    CHECK_STR(why, "In front can't be chosen: only Apps and Background can");
    band_error_text(-EIO, MEMORY_BAND_APPS, why, sizeof why);
    CHECK(strncmp(why, "the kernel said ", 16) == 0);

    /* sorting: the kernel's order, an unknown band last */
    struct proc_row a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.band_known = b.band_known = true;
    a.band = MEMORY_BAND_SYSTEM;
    b.band = MEMORY_BAND_BACKGROUND;
    CHECK(row_compare(&a, &b, COLUMN_BAND) < 0);
    b.band_known = false;
    a.band = MEMORY_BAND_BACKGROUND;
    CHECK(row_compare(&a, &b, COLUMN_BAND) < 0);
    CHECK_STR(column_info[COLUMN_BAND].key, "band");
    CHECK(!column_info[COLUMN_BAND].shown_by_default);  /* a call per program */
}

/* ------------------------------------------------- memory composition -- */

static uint64_t parts_sum(const uint64_t *parts)
{
    uint64_t sum = 0;
    for (int i = 0; i < MEM_PART_COUNT; i++)
        sum += parts[i];
    return sum;
}

static void test_memory_composition(void)
{
    const uint64_t mb = 1024 * 1024;
    struct memory_stats m;
    memset(&m, 0, sizeof m);
    m.reported = 512 * mb;
    m.managed = 500 * mb;
    m.available = 300 * mb;                         /* 200 MB in use */
    m.programs = 80 * mb;
    m.shared = 20 * mb;
    m.file_cache = 30 * mb;
    m.kernel_heap = 10 * mb;
    m.page_tables = 4 * mb;
    uint64_t parts[MEM_PART_COUNT];
    memory_composition(&m, parts);
    CHECK(parts[MEM_PROGRAMS] == 80 * mb);
    CHECK(parts[MEM_SHARED] == 20 * mb);
    CHECK(parts[MEM_FILE_CACHE] == 30 * mb);
    CHECK(parts[MEM_KERNEL_HEAP] == 10 * mb);
    CHECK(parts[MEM_PAGE_TABLES] == 4 * mb);
    CHECK(parts[MEM_KERNEL_OTHER] == 56 * mb);      /* 200 - 144 */
    CHECK(parts[MEM_FREE] == 300 * mb);
    CHECK(parts[MEM_RESERVED] == 12 * mb);
    CHECK(parts_sum(parts) == m.reported);          /* the bar is exactly full */
    /* K94: mapped file pages join the file cache; promised memory (no
     * RAM behind it) is in no part. */
    m.page_cache = 6 * mb;
    m.promised = 90 * mb;
    memory_composition(&m, parts);
    CHECK(parts[MEM_FILE_CACHE] == 36 * mb);
    CHECK(parts[MEM_KERNEL_OTHER] == 50 * mb);
    CHECK(parts_sum(parts) == m.reported);
    m.page_cache = 0;
    m.promised = 0;

    /* Parts read a moment apart can claim more than is in use: they are
     * cut, in order, and the bar still adds up. */
    m.programs = 400 * mb;
    memory_composition(&m, parts);
    CHECK(parts[MEM_PROGRAMS] == 200 * mb);
    CHECK(parts[MEM_SHARED] == 0);
    CHECK(parts[MEM_KERNEL_OTHER] == 0);
    CHECK(parts_sum(parts) == m.reported);

    /* Available above managed (a torn read): nothing in use, no wrap. */
    m.available = 900 * mb;
    memory_composition(&m, parts);
    CHECK(parts[MEM_FREE] == 500 * mb);
    CHECK(parts[MEM_PROGRAMS] == 0);
    CHECK(parts_sum(parts) == m.reported);

    /* The firmware reporting less than is managed: no negative reserve. */
    m.reported = 100 * mb;
    memory_composition(&m, parts);
    CHECK(parts[MEM_RESERVED] == 0);

    /* All zeros: all parts zero. */
    memset(&m, 0, sizeof m);
    memory_composition(&m, parts);
    CHECK(parts_sum(parts) == 0);
}

/* ---------------------------------------------------------- formatting -- */

/* Audit 17 L3: the accounts table read again keeps a slot per uid (rows
 * point at the names): a rename in place, a new uid added, a full table
 * leaves a new uid out, no slot changes its uid. */
static void test_accounts_merge(void)
{
    struct account_entry table[3], fresh[3];
    memset(table, 0, sizeof table);
    memset(fresh, 0, sizeof fresh);
    fresh[0].uid = 1000;
    strlcpy(fresh[0].name, "alice", sizeof fresh[0].name);
    fresh[1].uid = 0;
    strlcpy(fresh[1].name, "root", sizeof fresh[1].name);
    size_t n = accounts_merge(table, 0, 3, fresh, 2);
    CHECK_EQ(n, 2);
    const char *alice = table[0].name;
    /* a new account first in the list, alice renamed */
    fresh[0].uid = 1001;
    strlcpy(fresh[0].name, "bob", sizeof fresh[0].name);
    fresh[1].uid = 1000;
    strlcpy(fresh[1].name, "alice2", sizeof fresh[1].name);
    memset(fresh[1].name + 6, 'x', sizeof fresh[1].name - 6);   /* not NUL-ended */
    n = accounts_merge(table, n, 3, fresh, 2);
    CHECK_EQ(n, 3);
    CHECK_EQ(table[0].uid, 1000);
    CHECK(alice == table[0].name && strncmp(alice, "alice2", 6) == 0);
    CHECK_EQ(strlen(table[0].name), sizeof table[0].name - 1);
    CHECK_EQ(table[1].uid, 0);
    CHECK_EQ(table[2].uid, 1001);
    CHECK_STR(table[2].name, "bob");
    /* full: a fourth uid is left out, nothing moves */
    fresh[0].uid = 1002;
    strlcpy(fresh[0].name, "carol", sizeof fresh[0].name);
    n = accounts_merge(table, n, 3, fresh, 1);
    CHECK_EQ(n, 3);
    CHECK(table[0].uid == 1000 && table[1].uid == 0 && table[2].uid == 1001);
}

/* Audit 17 review L-7 (K1699): a uid no account names (a deleted
 * account's program) reads the accounts once, not at every sample. */
static void test_unknown_uid_reads_once(void)
{
    const uint32_t nobody = 0xFFFFFF00u;
    monitor_load_accounts();
    monitor_accounts_new_sample();
    uint32_t before = monitor_account_reads();
    CHECK_STR(monitor_user_name(nobody), "");
    for (int i = 0; i < 10; i++) {
        monitor_accounts_new_sample();
        CHECK_STR(monitor_user_name(nobody), "");
        CHECK_STR(monitor_user_name(nobody + 1), "");
    }
    /* one read for each new unknown uid, and at most one for the
     * ACCOUNTS_EVERY read - not one a sample */
    CHECK(monitor_account_reads() - before <= 3);
    CHECK_STR(monitor_user_name(0), "root");            /* root still named */
}

static void test_formatting(void)
{
    char text[32];
    format_bytes(0, text, sizeof text);
    CHECK_STR(text, "0 KB");
    format_bytes(1, text, sizeof text);
    CHECK_STR(text, "1 KB");                        /* rounded up: never "0" for something */
    format_bytes(512 * 1024, text, sizeof text);
    CHECK_STR(text, "512 KB");
    format_bytes(1024 * 1024, text, sizeof text);
    CHECK_STR(text, "1.0 MB");
    format_bytes(1310720, text, sizeof text);        /* 1.25 MB */
    CHECK_STR(text, "1.3 MB");
    /* audit 17 L3: rounded before the unit is chosen */
    format_bytes(1000ull * 1024 * 1024 - 20000, text, sizeof text);
    CHECK_STR(text, "1.0 GB");
    format_bytes(999ull * 1024 * 1024, text, sizeof text);
    CHECK_STR(text, "999.0 MB");
    format_bytes(3ull << 30, text, sizeof text);
    CHECK_STR(text, "3.0 GB");

    format_permille(0, text, sizeof text);
    CHECK_STR(text, "0%");
    format_permille(5, text, sizeof text);
    CHECK_STR(text, "0.5%");
    format_permille(123, text, sizeof text);
    CHECK_STR(text, "12.3%");
    format_permille(1000, text, sizeof text);
    CHECK_STR(text, "100%");
    format_permille(4000, text, sizeof text);
    CHECK_STR(text, "100%");

    format_uptime(0, text, sizeof text);
    CHECK_STR(text, "0:00:00:00");
    format_uptime((((2ull * 24 + 3) * 60 + 4) * 60 + 5) * 1000 + 999, text, sizeof text);
    CHECK_STR(text, "2:03:04:05");

    struct proc_row row;
    make_row(&row, 9, "x", 0, 0);
    format_status(&row, text, sizeof text);
    CHECK_STR(text, "Running");
    row.finished = true;
    row.exit_code = EXIT_KILLED;
    format_status(&row, text, sizeof text);
    CHECK_STR(text, "Ended (killed)");

    /* Network speeds: bits, powers of 1000; never "1000 Kbps". */
    format_bits_rate(0, text, sizeof text);
    CHECK_STR(text, "0 bps");
    format_bits_rate(850, text, sizeof text);
    CHECK_STR(text, "850 bps");
    format_bits_rate(12345, text, sizeof text);
    CHECK_STR(text, "12.3 Kbps");
    format_bits_rate(450000, text, sizeof text);
    CHECK_STR(text, "450 Kbps");
    format_bits_rate(999400, text, sizeof text);
    CHECK_STR(text, "999 Kbps");
    format_bits_rate(999600, text, sizeof text);
    CHECK_STR(text, "1.0 Mbps");
    format_bits_rate(4500000, text, sizeof text);
    CHECK_STR(text, "4.5 Mbps");
    format_bits_rate(1000000000, text, sizeof text);
    CHECK_STR(text, "1.0 Gbps");
    format_bits_rate(UINT64_MAX, text, sizeof text);
    CHECK(strstr(text, "Gbps") != NULL);            /* no overflow, no garbage */
    /* Disk speeds: bytes, powers of 1024. */
    format_bytes_rate(0, text, sizeof text);
    CHECK_STR(text, "0 B/s");
    format_bytes_rate(512, text, sizeof text);
    CHECK_STR(text, "512 B/s");
    format_bytes_rate(1024 * 12 + 300, text, sizeof text);
    CHECK_STR(text, "12.3 KB/s");
    format_bytes_rate(5 * 1024 * 1024, text, sizeof text);
    CHECK_STR(text, "5.0 MB/s");
    format_bytes_rate(1023 * 1024, text, sizeof text);
    CHECK_STR(text, "1.0 MB/s");                    /* not "1023 KB/s" */

    format_count(0, text, sizeof text);
    CHECK_STR(text, "0");
    format_count(999, text, sizeof text);
    CHECK_STR(text, "999");
    format_count(1234567, text, sizeof text);
    CHECK_STR(text, "1,234,567");
    format_count(UINT64_MAX, text, sizeof text);
    CHECK_STR(text, "18,446,744,073,709,551,615");
    char small[4];
    format_count(1234567, small, sizeof small);      /* cut, not overflowed */
    CHECK_EQ(strlen(small), 3);

    format_duration(45, text, sizeof text);
    CHECK_STR(text, "45 s");
    format_duration(12 * 60 + 5, text, sizeof text);
    CHECK_STR(text, "12 min");
    format_duration(3 * 3600 + 25 * 60, text, sizeof text);
    CHECK_STR(text, "3 h 25 min");
    format_duration(2 * 86400 + 3 * 3600 + 59, text, sizeof text);
    CHECK_STR(text, "2 d 3 h");

    format_cpu_time(0, text, sizeof text);
    CHECK_STR(text, "0:00:00");
    format_cpu_time((125ull * 3600 + 3 * 60) * 1000 + 999, text, sizeof text);
    CHECK_STR(text, "125:03:00");

    format_clock(0, text, sizeof text);
    CHECK_STR(text, "00:00:00");
    format_clock(1700000000, text, sizeof text);    /* 2023-11-14 22:13:20 UTC */
    CHECK_STR(text, "22:13:20");
    format_clock(-1, text, sizeof text);            /* before 1970: still a time */
    CHECK_STR(text, "23:59:59");

    format_mhz(0, text, sizeof text);
    CHECK_STR(text, "");
    format_mhz(800, text, sizeof text);
    CHECK_STR(text, "800 MHz");
    format_mhz(2400, text, sizeof text);
    CHECK_STR(text, "2.40 GHz");
    format_mhz(2996, text, sizeof text);
    CHECK_STR(text, "3.00 GHz");

    format_ipv4(0, text, sizeof text);
    CHECK_STR(text, "-");
    format_ipv4(NET_IPV4(10, 0, 2, 15), text, sizeof text);
    CHECK_STR(text, "10.0.2.15");
    format_ipv4(0xFFFFFF00u, text, sizeof text);
    CHECK_STR(text, "255.255.255.0");
    const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0xAB };
    format_mac(mac, text, sizeof text);
    CHECK_STR(text, "52:54:00:12:34:ab");
}

/* ------------------------------------------------------------- groups -- */

static struct proc_row group_row(int64_t pid, const char *name, uint32_t uid, uint32_t flags,
                                uint32_t cpu)
{
    struct proc_row r;
    memset(&r, 0, sizeof r);
    r.pid = pid;
    strlcpy(r.name, name, sizeof r.name);
    r.uid = uid;
    r.flags = flags;
    r.cpu_permille = cpu;
    r.threads = 1;
    r.user = "";
    return r;
}

static void test_groups(void)
{
    /* Who is whose, for alice (uid 1000). */
    struct proc_row init = group_row(1, "initk", 0, PROCESS_ENTRY_INIT, 0);
    struct proc_row service = group_row(3, "netk", 100, PROCESS_ENTRY_SERVICE, 0);
    struct proc_row service_as_alice = group_row(4, "oddk", 1000, PROCESS_ENTRY_SERVICE, 0);
    struct proc_row login = group_row(5, "login", UID_NOBODY_ID, 0, 0);
    struct proc_row root_shell = group_row(6, "shell", 0, 0, 0);
    struct proc_row mine = group_row(7, "notepad", 1000, 0, 0);
    struct proc_row bobs = group_row(8, "paint", 1001, 0, 0);
    struct proc_row account = group_row(9, "helper", 999, 0, 0);
    CHECK_EQ(process_group(&init, 1000), GROUP_SYSTEM);
    CHECK_EQ(process_group(&service, 1000), GROUP_SYSTEM);
    CHECK_EQ(process_group(&service_as_alice, 1000), GROUP_SYSTEM);   /* a service anyway */
    CHECK_EQ(process_group(&login, 1000), GROUP_SYSTEM);
    CHECK_EQ(process_group(&root_shell, 1000), GROUP_SYSTEM);
    CHECK_EQ(process_group(&mine, 1000), GROUP_USER);
    CHECK_EQ(process_group(&bobs, 1000), GROUP_OTHER);
    CHECK_EQ(process_group(&account, 1000), GROUP_SYSTEM);
    /* For root: its own programs that are not services are "yours";
     * process 1 and the services stay the system's. */
    CHECK_EQ(process_group(&root_shell, 0), GROUP_USER);
    CHECK_EQ(process_group(&init, 0), GROUP_SYSTEM);
    CHECK_EQ(process_group(&service, 0), GROUP_SYSTEM);
    CHECK_EQ(process_group(&mine, 0), GROUP_OTHER);
    /* Unknown identity (UINT32_MAX): nothing is "yours". */
    CHECK_EQ(process_group(&mine, UINT32_MAX), GROUP_OTHER);
    CHECK_STR(group_title(GROUP_SYSTEM), "Kovalen processes");
    CHECK_STR(group_key(GROUP_USER), "yours");

    /* The grouped view, pid order in, sorted by CPU (descending) within
     * each group. */
    static struct proc_row rows[8];
    rows[0] = init;
    rows[1] = group_row(3, "netk", 100, PROCESS_ENTRY_SERVICE, 50);
    rows[2] = group_row(5, "login", UID_NOBODY_ID, 0, 10);
    rows[3] = group_row(7, "notepad", 1000, 0, 20);
    rows[4] = group_row(8, "paint", 1001, 0, 0);
    rows[5] = group_row(10, "spin", 1000, 0, 300);
    rows[6] = group_row(11, "files", 1000, 0, 20);
    static uint16_t view[VIEW_MAX];
    size_t counts[GROUP_COUNT];
    size_t n = build_grouped_view(rows, 7, "", COLUMN_CPU, true, 1000, 0, true, NULL, 0, view,
                                  counts);
    /* Yours: header, spin (300), notepad (20), files (20: pid order kept);
     * Kovalen: header, kernel, netk, login, initk; others: header, paint. */
    CHECK_EQ(n, 11);
    CHECK_EQ(view[0], VIEW_HEADER(GROUP_USER));
    CHECK_EQ(view[1], 5);
    CHECK_EQ(view[2], 3);
    CHECK_EQ(view[3], 6);
    CHECK_EQ(view[4], VIEW_HEADER(GROUP_SYSTEM));
    CHECK_EQ(view[5], VIEW_KERNEL);
    CHECK_EQ(view[6], 1);
    CHECK_EQ(view[7], 2);
    CHECK_EQ(view[8], 0);
    CHECK_EQ(view[9], VIEW_HEADER(GROUP_OTHER));
    CHECK_EQ(view[10], 4);
    CHECK_EQ(counts[GROUP_USER], 3);
    CHECK_EQ(counts[GROUP_SYSTEM], 4);         /* the kernel's line counts */
    CHECK_EQ(counts[GROUP_OTHER], 1);
    CHECK(VIEW_IS_ROW(view[1]) && !VIEW_IS_ROW(view[0]) && !VIEW_IS_ROW(view[5]));
    CHECK(VIEW_IS_HEADER(view[4]) && !VIEW_IS_HEADER(view[5]) && !VIEW_IS_HEADER(view[1]));
    CHECK_EQ(VIEW_GROUP(view[9]), GROUP_OTHER);
    /* Ascending by name within the groups. */
    n = build_grouped_view(rows, 7, "", COLUMN_NAME, false, 1000, 0, false, NULL, 0, view,
                           NULL);
    CHECK_EQ(n, 10);
    CHECK_EQ(view[1], 6);                       /* files, notepad, spin */
    CHECK_EQ(view[2], 3);
    CHECK_EQ(view[3], 5);
    CHECK_EQ(view[4], VIEW_HEADER(GROUP_SYSTEM));
    CHECK_EQ(view[5], 0);                       /* initk, login, netk: no kernel line */
    /* Folding Kovalen keeps its header only; the others are untouched. */
    n = build_grouped_view(rows, 7, "", COLUMN_PID, false, 1000, 1u << GROUP_SYSTEM, true,
                           NULL, 0,
                           view, counts);
    CHECK_EQ(n, 7);
    CHECK_EQ(view[4], VIEW_HEADER(GROUP_SYSTEM));
    CHECK_EQ(view[5], VIEW_HEADER(GROUP_OTHER));
    CHECK_EQ(counts[GROUP_SYSTEM], 4);         /* still counted while folded */
    /* A filter: groups without a match get no header; "kern" finds the
     * kernel's line. */
    n = build_grouped_view(rows, 7, "pai", COLUMN_PID, false, 1000, 0, true, NULL, 0, view,
                           NULL);
    CHECK_EQ(n, 2);
    CHECK_EQ(view[0], VIEW_HEADER(GROUP_OTHER));
    CHECK_EQ(view[1], 4);
    n = build_grouped_view(rows, 7, "KERN", COLUMN_PID, false, 1000, 0, true, NULL, 0, view,
                           NULL);
    CHECK_EQ(n, 2);
    CHECK_EQ(view[1], VIEW_KERNEL);
    CHECK_EQ(build_grouped_view(rows, 7, "zzz", COLUMN_PID, false, 1000, 0, true, NULL, 0,
                                view, NULL),
             0);
    /* Only one person: no "others" header at all. */
    n = build_grouped_view(rows, 4, "", COLUMN_PID, false, 1000, 0, false, NULL, 0, view,
                           counts);
    CHECK_EQ(counts[GROUP_OTHER], 0);
    for (size_t i = 0; i < n; i++)
        CHECK(view[i] != VIEW_HEADER(GROUP_OTHER));

    /* The kernel's line: busy minus the programs, never below 0. */
    struct kernel_line k;
    struct memory_stats mem;
    memset(&mem, 0, sizeof mem);
    mem.kernel_heap = 4u << 20;
    mem.page_tables = 1u << 20;
    kernel_line_compute(rows, 7, 500, 20, -1, &mem, &k);
    CHECK_EQ(k.cpu_permille, 500 - 400);
    CHECK_EQ(k.threads, 20 - 7);
    CHECK_EQ(k.memory_bytes, 5u << 20);
    kernel_line_compute(rows, 7, 100, 3, -1, NULL, &k);
    CHECK_EQ(k.cpu_permille, 0);                /* the programs' share was more */
    CHECK_EQ(k.threads, 0);
    CHECK_EQ(k.memory_bytes, 0);
    /* With the kernel's threads listed (K145): as many as its rows. */
    kernel_line_compute(rows, 7, 500, 20, 9, &mem, &k);
    CHECK_EQ(k.threads, 9);
    CHECK_EQ(k.cpu_permille, 500 - 400);
}

/* ------------------------------------------------- the kernel's threads -- */

static void test_kernel_threads(void)
{
    /* What the kernel sends, checked as any input. */
    static struct kernel_thread_entry in[5];
    memset(in, 0, sizeof in);
    in[0] = (struct kernel_thread_entry){ .id = 1, .name = "main", .cpu_ns = 2000000000ull,
                                          .cpu = 0, .state = KERNEL_THREAD_RUNNING };
    in[1] = (struct kernel_thread_entry){ .id = 4, .name = "blkflush", .cpu_ns = 50000000ull,
                                          .cpu = 3, .state = KERNEL_THREAD_WAITING,
                                          .flags = KERNEL_THREAD_IDLE_WAIT };
    in[2] = (struct kernel_thread_entry){ .id = 6, .name = "", .state = KERNEL_THREAD_READY };
    memset(in[3].name, 'x', sizeof in[3].name);         /* no end: left out */
    in[3].id = 7;
    in[4] = (struct kernel_thread_entry){ .id = 9, .name = "net\x1b[2J", .cpu_ns = 0,
                                          .state = KERNEL_THREAD_READY };
    static struct kthread_row now[8], before[8];
    size_t n = kthreads_build(in, 5, now, 8);
    CHECK_EQ(n, 3);
    CHECK_STR(now[0].name, "main");
    CHECK_STR(now[1].name, "blkflush");
    CHECK_EQ(now[1].cpu, -1);                   /* only a running one has a CPU */
    CHECK_STR(now[2].name, "net?[2J");          /* no escape reaches the screen */
    CHECK_STR(kthread_state_text(&now[0]), "Running");
    CHECK_STR(kthread_state_text(&now[1]), "Idle");
    CHECK_STR(kthread_state_text(&now[2]), "Ready");
    CHECK_EQ(kthreads_build(in, 5, now, 1), 1);     /* never more than max */

    /* CPU: matched by id over 1 s on 2 processors. main used 500 ms more
     * (25%); blkflush is new, so all its 50 ms count (2.5%). */
    kthreads_build(in, 5, now, 8);
    before[0] = now[0];
    before[0].cpu_ns -= 500000000ull;
    before[1] = now[2];                         /* another id: no match for blkflush */
    kthreads_compute_cpu(now, 3, before, 2, 1000, 2);
    CHECK_EQ(now[0].cpu_permille, 250);
    CHECK_EQ(now[1].cpu_permille, 25);
    CHECK_EQ(now[2].cpu_permille, 0);
    kthreads_compute_cpu(now, 3, NULL, 0, 0, 2);    /* no previous sample */
    CHECK_EQ(now[0].cpu_permille, 0);

    /* In the view: under the kernel's line, sorted by CPU (descending),
     * then found by their own names in a search. */
    kthreads_build(in, 5, now, 8);
    now[0].cpu_permille = 10;
    now[1].cpu_permille = 300;
    now[2].cpu_permille = 20;
    static struct proc_row rows[2];
    memset(rows, 0, sizeof rows);
    rows[0] = group_row(1, "initk", 0, PROCESS_ENTRY_INIT, 0);
    rows[1] = group_row(7, "notepad", 1000, 0, 20);
    static uint16_t view[VIEW_MAX];
    size_t counts[GROUP_COUNT];
    size_t v = build_grouped_view(rows, 2, "", COLUMN_CPU, true, 1000, 0, true, now, 3, view,
                                  counts);
    /* Yours: header, notepad; Kovalen: header, kernel, blkflush, net, main, initk. */
    CHECK_EQ(v, 8);
    CHECK_EQ(view[2], VIEW_HEADER(GROUP_SYSTEM));
    CHECK_EQ(view[3], VIEW_KERNEL);
    CHECK_EQ(view[4], VIEW_KTHREAD(1));
    CHECK_EQ(view[5], VIEW_KTHREAD(2));
    CHECK_EQ(view[6], VIEW_KTHREAD(0));
    CHECK_EQ(view[7], 0);
    CHECK(VIEW_IS_KTHREAD(view[4]) && !VIEW_IS_KTHREAD(view[3]) && !VIEW_IS_ROW(view[4]) &&
          !VIEW_IS_HEADER(view[4]) && !VIEW_IS_KTHREAD(view[2]) && !VIEW_IS_KTHREAD(view[7]));
    CHECK_EQ(VIEW_KTHREAD_INDEX(view[5]), 2);
    CHECK_EQ(counts[GROUP_SYSTEM], 2);         /* the threads are the kernel's line's */
    /* By name, ascending. */
    v = build_grouped_view(rows, 2, "", COLUMN_NAME, false, 1000, 0, true, now, 3, view, NULL);
    CHECK_EQ(view[4], VIEW_KTHREAD(1));         /* blkflush, main, net */
    CHECK_EQ(view[5], VIEW_KTHREAD(0));
    CHECK_EQ(view[6], VIEW_KTHREAD(2));
    /* A search for one thread: the kernel's line with only that thread. */
    v = build_grouped_view(rows, 2, "flush", COLUMN_PID, false, 1000, 0, true, now, 3, view,
                           NULL);
    CHECK_EQ(v, 3);
    CHECK_EQ(view[0], VIEW_HEADER(GROUP_SYSTEM));
    CHECK_EQ(view[1], VIEW_KERNEL);
    CHECK_EQ(view[2], VIEW_KTHREAD(1));
    /* "kernel" finds them all; folded, none shows. */
    v = build_grouped_view(rows, 2, "kernel", COLUMN_PID, false, 1000, 0, true, now, 3, view,
                           NULL);
    CHECK_EQ(v, 5);
    v = build_grouped_view(rows, 2, "", COLUMN_PID, false, 1000, 1u << GROUP_SYSTEM, true, now,
                           3, view, NULL);
    CHECK_EQ(v, 3);
    /* Without the kernel's line (an older kernel): no thread rows either. */
    v = build_grouped_view(rows, 2, "", COLUMN_PID, false, 1000, 0, false, now, 3, view, NULL);
    for (size_t i = 0; i < v; i++)
        CHECK(!VIEW_IS_KTHREAD(view[i]) && view[i] != VIEW_KERNEL);
}

/* ----------------------------------------------------------- services -- */

static void test_services(void)
{
    static struct init_service_brief b[6];
    static struct init_service_status st[6];
    static int errs[6];
    static struct service_row rows[SERVICES_MAX];
    memset(b, 0, sizeof b);
    memset(st, 0, sizeof st);
    memset(errs, 0, sizeof errs);
    strlcpy(b[0].name, "accountk", sizeof b[0].name);
    b[0].state = INIT_STATE_READY;
    b[0].flags = INIT_SERVICE_CRITICAL | INIT_SERVICE_PROTECTED | INIT_SERVICE_ACCOUNTS;
    strlcpy(st[0].name, "accountk", sizeof st[0].name);
    strlcpy(st[0].description, "The accounts\nand passwords", sizeof st[0].description);
    strlcpy(st[0].user, "accountk", sizeof st[0].user);
    st[0].pid = 3;
    st[0].state = INIT_STATE_READY;
    st[0].flags = b[0].flags;
    /* A name that never ends in its field: dropped. */
    memset(b[1].name, 'a', sizeof b[1].name);
    /* A name no service can have: dropped. */
    strlcpy(b[2].name, "../etc", sizeof b[2].name);
    /* netk: its STATUS failed - the LIST's line stays. */
    strlcpy(b[3].name, "netk", sizeof b[3].name);
    b[3].state = INIT_STATE_STARTING;
    b[3].restarts = 2;
    errs[3] = -ETIMEDOUT;
    /* accountk again: dropped. */
    b[4] = b[0];
    /* sessionk: failed, with its reason; the STATUS (newer) says failed
     * while the LIST said waiting. */
    strlcpy(b[5].name, "sessionk", sizeof b[5].name);
    b[5].state = INIT_STATE_WAITING;
    strlcpy(st[5].name, "sessionk", sizeof st[5].name);
    st[5].state = INIT_STATE_FAILED;
    st[5].pid = -4;                             /* nonsense: no process */
    strlcpy(st[5].why, "crashed 3 times in 60 s", sizeof st[5].why);
    memset(st[5].user, 'r', sizeof st[5].user); /* not ended: cut, not overrun */
    size_t n = services_build(b, 6, st, errs, rows, SERVICES_MAX);
    CHECK_EQ(n, 3);
    CHECK_STR(rows[0].name, "accountk");
    CHECK_STR(rows[0].user, "accountk");
    CHECK_STR(rows[0].description, "The accounts?and passwords");
    CHECK_EQ(rows[0].pid, 3);
    CHECK(rows[0].detailed);
    CHECK_STR(rows[1].name, "netk");
    CHECK(!rows[1].detailed);
    CHECK_EQ(rows[1].state, INIT_STATE_STARTING);
    CHECK_EQ(rows[1].restarts, 2);
    CHECK_STR(rows[1].user, "");
    CHECK_STR(rows[2].name, "sessionk");
    CHECK_EQ(rows[2].state, INIT_STATE_FAILED);
    CHECK_EQ(rows[2].pid, 0);
    CHECK_EQ(strlen(rows[2].user), INIT_SERVICE_NAME_SIZE - 1);
    char text[200];
    service_state_text(&rows[2], text, sizeof text);
    CHECK_STR(text, "failed: crashed 3 times in 60 s");
    service_state_text(&rows[0], text, sizeof text);
    CHECK_STR(text, "ready");
    /* A STATUS about another service is not taken for this one. */
    strlcpy(st[3].name, "accountk", sizeof st[3].name);
    errs[3] = 0;
    n = services_build(b, 6, st, errs, rows, SERVICES_MAX);
    CHECK(!rows[1].detailed);
    /* No room: at most `max`. */
    CHECK_EQ(services_build(b, 6, st, errs, rows, 1), 1);
    CHECK_EQ(services_build(b, 6, NULL, NULL, rows, SERVICES_MAX), 3);

    /* What the buttons offer. */
    struct service_context c = { .init_up = true, .we_are_root = true, .has_row = true,
                                 .state = INIT_STATE_READY, .flags = 0 };
    char why[96];
    CHECK(!service_action_allowed(SERVICE_START, &c, why, sizeof why));
    CHECK_STR(why, "It is running already");
    CHECK(service_action_allowed(SERVICE_STOP, &c, why, sizeof why));
    CHECK(service_action_allowed(SERVICE_RESTART, &c, why, sizeof why));
    c.flags = INIT_SERVICE_PROTECTED;           /* root included: no */
    CHECK(!service_action_allowed(SERVICE_STOP, &c, why, sizeof why));
    CHECK_STR(why, "It is protected: nobody may stop it, root included");
    CHECK(!service_action_allowed(SERVICE_RESTART, &c, why, sizeof why));
    c.state = INIT_STATE_FAILED;
    CHECK(service_action_allowed(SERVICE_START, &c, why, sizeof why));   /* starting: yes */
    c.flags = 0;
    c.we_are_root = false;                      /* a person: initk's rule */
    CHECK(!service_action_allowed(SERVICE_START, &c, why, sizeof why));
    CHECK_STR(why, "Only root may start, stop or restart services");
    CHECK(!service_action_allowed(SERVICE_RESTART, &c, why, sizeof why));
    c.we_are_root = true;
    c.flags = INIT_SERVICE_LEFT_OUT;
    CHECK(!service_action_allowed(SERVICE_START, &c, why, sizeof why));
    c.flags = 0;
    c.state = INIT_STATE_STOPPED;
    CHECK(!service_action_allowed(SERVICE_STOP, &c, why, sizeof why));
    CHECK(service_action_allowed(SERVICE_START, &c, why, sizeof why));
    c.has_row = false;
    CHECK(!service_action_allowed(SERVICE_START, &c, why, sizeof why));
    c.has_row = true;
    c.init_up = false;
    CHECK(!service_action_allowed(SERVICE_START, &c, why, sizeof why));
    CHECK_EQ(service_action_op(SERVICE_RESTART), INIT_MSG_RESTART);
    CHECK_STR(service_action_verb(SERVICE_STOP), "stop");
    /* initk's answers, in words. */
    service_error_text(SERVICE_STOP, "accountk", INIT_SERVICE_PROTECTED, -EPERM, text,
                       sizeof text);
    CHECK(strstr(text, "protected") != NULL);
    service_error_text(SERVICE_STOP, "netk", 0, -EPERM, text, sizeof text);
    CHECK_STR(text, "initk refused: only root may stop a service.");
    service_error_text(SERVICE_START, "netk", 0, -EALREADY, text, sizeof text);
    CHECK_STR(text, "netk is already running; nothing to do.");
    service_error_text(SERVICE_RESTART, "netk", 0, 0, text, sizeof text);
    CHECK_STR(text, "Asked initk to restart netk.");

    /* Starting at boot (K148). */
    c = (struct service_context){ .init_up = true, .we_are_root = true, .has_row = true,
                                  .state = INIT_STATE_READY, .boot = INIT_BOOT_ENABLED };
    CHECK(service_action_allowed(SERVICE_DISABLE, &c, why, sizeof why));
    CHECK(!service_action_allowed(SERVICE_ENABLE, &c, why, sizeof why));
    CHECK_STR(why, "It starts at boot already");
    c.boot = INIT_BOOT_DISABLED;
    CHECK(service_action_allowed(SERVICE_ENABLE, &c, why, sizeof why));
    CHECK(!service_action_allowed(SERVICE_DISABLE, &c, why, sizeof why));
    c.flags = INIT_SERVICE_LEFT_OUT;           /* left out of this boot: still yes */
    CHECK(service_action_allowed(SERVICE_ENABLE, &c, why, sizeof why));
    c.flags = 0;
    c.boot = INIT_BOOT_REQUIRED;               /* root included: no */
    CHECK(!service_action_allowed(SERVICE_DISABLE, &c, why, sizeof why));
    CHECK_STR(why, "The system needs it: it can't be disabled");
    c.boot = INIT_BOOT_DISABLED;
    c.we_are_root = false;
    CHECK(!service_action_allowed(SERVICE_ENABLE, &c, why, sizeof why));
    CHECK_STR(why, "Only root may change what starts at boot");
    CHECK_EQ(service_action_op(SERVICE_DISABLE), INIT_MSG_DISABLE);
    CHECK_STR(service_action_verb(SERVICE_ENABLE), "enable");
    service_error_text(SERVICE_DISABLE, "netk", 0, 0, text, sizeof text);
    CHECK_STR(text, "netk will not start at the next boot.");
    service_error_text(SERVICE_ENABLE, "netk", 0, -EPERM, text, sizeof text);
    CHECK(strstr(text, "only root may enable") != NULL);
    service_error_text(SERVICE_DISABLE, "netk", 0, -EBUSY, text, sizeof text);
    CHECK(strstr(text, "being saved by another program") != NULL);
    /* Whether a change lasts, said plainly (init_client). */
    CHECK(init_boot_list_text(INIT_BOOT_LIST_DISK) == NULL);
    CHECK(strstr(init_boot_list_text(INIT_BOOT_LIST_MEMORY), "won't last past this boot") != NULL);
    CHECK(strstr(init_boot_list_text(INIT_BOOT_LIST_ENCRYPTED), "first login") != NULL);
    CHECK(strstr(init_boot_list_text(INIT_BOOT_LIST_LOCKED), "won't be kept") != NULL);
}

/* -------------------------------------------------------- startup apps -- */

/* Startup impact (K146): made-up readings against startup.h's thresholds,
 * and a list as the desktop writes it, read back as the page reads it. */
static void test_startup_impact(void)
{
    CHECK_EQ(startup_impact_rate(0, 0), STARTUP_IMPACT_LOW);
    CHECK_EQ(startup_impact_rate(299, 300 * 1024 - 1), STARTUP_IMPACT_LOW);
    CHECK_EQ(startup_impact_rate(300, 0), STARTUP_IMPACT_MEDIUM);       /* at least */
    CHECK_EQ(startup_impact_rate(0, 300 * 1024), STARTUP_IMPACT_MEDIUM);
    CHECK_EQ(startup_impact_rate(1000, 3 * 1024 * 1024), STARTUP_IMPACT_MEDIUM);
    CHECK_EQ(startup_impact_rate(1001, 0), STARTUP_IMPACT_HIGH);        /* more than */
    CHECK_EQ(startup_impact_rate(0, 3 * 1024 * 1024 + 1), STARTUP_IMPACT_HIGH);
    CHECK_EQ(startup_impact_rate(5, 50u * 1024 * 1024), STARTUP_IMPACT_HIGH);  /* either one */
    CHECK_STR(startup_impact_text(STARTUP_IMPACT_HIGH), "High");
    CHECK_STR(startup_impact_text(STARTUP_IMPACT_NONE), "Not measured");

    /* In memory only, in a domain of its own: nobody's list is touched. */
    struct settings *s = settings_open("taskmgr-selftest");
    CHECK(s != NULL);
    if (s == NULL)
        return;
    settings_remove_all(s);
    static const char *const lines[][3] = {
        { "app.busy", "program", "\"spin\"" },
        { "app.busy", "impact_cpu_ms", "2400" },
        { "app.busy", "impact_read_bytes", "0" },
        { "app.busy", "impact", "\"low\"" },        /* the word doesn't count: the numbers do */
        { "app.reader", "program", "\"files\"" },
        { "app.reader", "impact_cpu_ms", "40" },
        { "app.reader", "impact_read_bytes", "400000" },
        { "app.new", "program", "\"notepad\"" },
        { "app.odd", "program", "\"calc\"" },
        { "app.odd", "impact_cpu_ms", "\"lots\"" },
    };
    char why[96];
    for (size_t i = 0; i < sizeof lines / sizeof lines[0]; i++)
        CHECK_EQ(settings_set_text(s, lines[i][0], lines[i][1], lines[i][2], why, sizeof why),
                 0);
    struct startup_entry list[4];
    CHECK_EQ(startup_load(s, list, 4), 4);
    CHECK_EQ(list[0].impact, STARTUP_IMPACT_HIGH);
    CHECK_EQ(list[0].impact_cpu_ms, 2400);
    CHECK_EQ(list[1].impact, STARTUP_IMPACT_MEDIUM);
    CHECK_EQ(list[1].impact_read_bytes, 400000);
    CHECK_EQ(list[2].impact, STARTUP_IMPACT_NONE);         /* never measured */
    CHECK_EQ(list[3].impact, STARTUP_IMPACT_NONE);         /* not a number */
    CHECK_EQ(startup_remove(s, "busy"), 0);
    CHECK_EQ(settings_type_of(s, "app.busy", "impact_cpu_ms", NULL), SETTINGS_NONE);
    settings_close(s);
}

static void test_startup(void)
{
    struct startup_entry e;
    char why[160];
    memset(&e, 0, sizeof e);
    /* Command lines. */
    CHECK_EQ(startup_parse_command("  notepad  /home/a/todo.txt ", &e, why, sizeof why), 0);
    CHECK_STR(e.program, "notepad");
    CHECK_EQ(e.argument_count, 1);
    CHECK_STR(e.arguments[0], "/home/a/todo.txt");
    CHECK_EQ(startup_parse_command("paint \"/home/a/my picture.png\" x", &e, why, sizeof why), 0);
    CHECK_EQ(e.argument_count, 2);
    CHECK_STR(e.arguments[0], "/home/a/my picture.png");
    char text[STARTUP_COMMAND_MAX];
    startup_command_text(&e, text, sizeof text);
    CHECK_STR(text, "paint \"/home/a/my picture.png\" x");
    CHECK(startup_parse_command("paint \"open", &e, why, sizeof why) < 0);
    CHECK(startup_parse_command("   ", &e, why, sizeof why) < 0);
    CHECK(startup_parse_command("a 1 2 3 4 5 6 7", &e, why, sizeof why) < 0);
    /* What may never be a startup app, or not run as written. */
    CHECK(startup_parse_command("desktop", &e, why, sizeof why) < 0);
    CHECK(strstr(why, "part of the system") != NULL);
    CHECK(startup_parse_command("/bin/sessionk", &e, why, sizeof why) < 0);
    CHECK(startup_parse_command("initk", &e, why, sizeof why) < 0);
    CHECK(startup_parse_command("../bin/notepad", &e, why, sizeof why) < 0);
    CHECK(startup_parse_command("/bin/../tmp/x", &e, why, sizeof why) < 0);
    CHECK(startup_parse_command("/disk//x", &e, why, sizeof why) < 0);
    CHECK(startup_parse_command("/disk/apps/", &e, why, sizeof why) < 0);
    CHECK(startup_parse_command(".hidden", &e, why, sizeof why) < 0);
    CHECK_EQ(startup_parse_command("/disk/apps/tool --go", &e, why, sizeof why), 0);
    startup_program_path(e.program, text, sizeof text);
    CHECK_STR(text, "/disk/apps/tool");
    startup_program_path("notepad", text, sizeof text);
    CHECK_STR(text, "/bin/notepad");
    startup_default_name("calc", text, sizeof text);
    CHECK_STR(text, "Calculator");
    startup_default_name("/disk/apps/tool", text, sizeof text);
    CHECK_STR(text, "tool");
    const char *const *programs, *const *names;
    CHECK(startup_known_apps(&programs, &names) >= 10);
    CHECK_STR(programs[1], "notepad");

    /* The list: written, read back, edited, removed - in memory first
     * (a domain of its own, so nobody's real list is touched). */
    struct settings *s = settings_open("taskmgr-selftest");
    CHECK(s != NULL);
    if (s == NULL)
        return;
    settings_remove_all(s);
    static struct startup_entry list[STARTUP_MAX];
    CHECK_EQ(startup_load(s, list, STARTUP_MAX), 0);
    memset(&e, 0, sizeof e);
    CHECK_EQ(startup_parse_command("notepad /home/a/b.txt", &e, why, sizeof why), 0);
    startup_new_id(list, 0, e.program, e.id, sizeof e.id);
    CHECK_STR(e.id, "notepad");
    strlcpy(e.name, "Notes", sizeof e.name);
    e.enabled = true;
    CHECK_EQ(startup_store(s, &e), 0);
    struct startup_entry second;
    memset(&second, 0, sizeof second);
    strlcpy(second.program, "/disk/My Apps/Tool.X", sizeof second.program);
    size_t n = startup_load(s, list, STARTUP_MAX);
    CHECK_EQ(n, 1);
    startup_new_id(list, n, "notepad", second.id, sizeof second.id);
    CHECK_STR(second.id, "notepad-2");
    startup_new_id(list, n, second.program, second.id, sizeof second.id);
    CHECK_STR(second.id, "tool-x");
    second.enabled = false;
    CHECK_EQ(startup_store(s, &second), 0);
    /* Hand-written damage: a program that is not text, an id that can't
     * be one, a section with no program. */
    CHECK_EQ(settings_set_text(s, "app.broken", "program", "5", why, sizeof why), 0);
    CHECK_EQ(settings_set_text(s, "app.UPPER", "program", "\"calc\"", why, sizeof why), 0);
    CHECK_EQ(settings_set_text(s, "app.empty", "name", "\"Nothing\"", why, sizeof why), 0);
    CHECK_EQ(settings_set_text(s, "other", "program", "\"calc\"", why, sizeof why), 0);
    n = startup_load(s, list, STARTUP_MAX);
    CHECK_EQ(n, 2);
    CHECK_STR(list[0].id, "notepad");
    CHECK_STR(list[0].name, "Notes");
    CHECK_STR(list[0].program, "notepad");
    CHECK_EQ(list[0].argument_count, 1);
    CHECK_STR(list[0].arguments[0], "/home/a/b.txt");
    CHECK(list[0].enabled);
    CHECK_EQ(list[0].last_start, 0);
    CHECK_STR(list[1].id, "tool-x");
    CHECK_STR(list[1].name, "Tool.X");          /* no name given: the file's */
    CHECK(!list[1].enabled);
    /* The runner's results. */
    list[0].last_start = 1765000000;
    strlcpy(list[0].last_result, "started (process 41)", sizeof list[0].last_result);
    list[0].last_ok = true;
    list[0].last_pid = 41;
    CHECK_EQ(startup_store_result(s, &list[0]), 0);
    /* Too many arguments written by hand: loaded, but refused to run. */
    const char *many[] = { "1", "2", "3", "4", "5", "6", "7" };
    CHECK_EQ(settings_set_list(s, "app.tool-x", "arguments", many, 7), 0);
    n = startup_load(s, list, STARTUP_MAX);
    CHECK_EQ(list[0].last_start, 1765000000);
    CHECK_STR(list[0].last_result, "started (process 41)");
    CHECK(list[0].last_ok);
    CHECK_EQ(list[0].last_pid, 41);
    CHECK(startup_check(&list[1], why, sizeof why) < 0);
    CHECK(startup_check(&list[0], why, sizeof why) == 0);
    /* Removed: gone from the list; again: -ENOENT. */
    CHECK_EQ(startup_remove(s, "tool-x"), 0);
    CHECK_EQ(startup_remove(s, "tool-x"), -ENOENT);
    CHECK_EQ(startup_remove(s, "../x"), -EINVAL);
    CHECK_EQ(startup_load(s, list, STARTUP_MAX), 1);

    /* Saved (atomically, by the settings library) and read back from the
     * file - where there is a /config to save in. */
    int err = settings_save(s);
    if (err == 0) {
        struct settings *again = settings_open("taskmgr-selftest");
        n = startup_load(again, list, STARTUP_MAX);
        CHECK_EQ(n, 1);
        CHECK_STR(list[0].program, "notepad");
        CHECK_STR(list[0].arguments[0], "/home/a/b.txt");
        CHECK_EQ(list[0].last_pid, 41);
        settings_remove_all(again);
        settings_close(again);
    } else {
        printf("taskmgr selftest: the startup list was not saved (%s): no /config? "
               "The file part is left out.\n", error_name(err));
    }
    settings_close(s);
}

/* ------------------------------------------- traffic, Run, JSON (TK7) -- */

/* A row with traffic counters, for rows_compute_io. */
static struct proc_row io_row(int64_t pid, bool known, uint64_t disk, uint64_t net)
{
    struct proc_row r;
    memset(&r, 0, sizeof r);
    r.pid = pid;
    r.io_known = known;
    r.disk_bytes = disk;
    r.net_bytes = net;
    return r;
}

static void test_traffic(void)
{
    struct proc_row old[3] = { io_row(5, true, 1000, 0), io_row(7, false, 0, 0),
                               io_row(9, true, 5000, 900) };
    struct proc_row now[5] = { io_row(5, true, 3000, 500), io_row(6, true, 400, 40),
                               io_row(7, true, 100, 100), io_row(8, false, 0, 0),
                               io_row(9, true, 4000, 1900) };
    rows_compute_io(now, 5, NULL, 0, 1000);            /* no baseline: nothing */
    for (int i = 0; i < 5; i++)
        CHECK(!now[i].io_rated);
    rows_compute_io(now, 5, old, 3, 1000);
    CHECK(now[0].io_rated);
    CHECK_EQ(now[0].disk_rate, 2000);
    CHECK_EQ(now[0].net_rate, 500);
    CHECK(now[1].io_rated);                             /* started since: all of it */
    CHECK_EQ(now[1].disk_rate, 400);
    CHECK(!now[2].io_rated);                            /* no counters last time */
    CHECK(!now[3].io_rated);                            /* not told (another account) */
    CHECK(now[4].io_rated);
    CHECK_EQ(now[4].disk_rate, 0);                      /* went backwards: 0, not 2^64 */
    CHECK_EQ(now[4].net_rate, 1000);
    rows_compute_io(now, 5, old, 3, 0);                 /* no time passed */
    CHECK(!now[0].io_rated);

    /* sorting: not told sorts below 0 B/s */
    struct proc_row a = io_row(1, true, 0, 0), b = io_row(2, false, 0, 0);
    a.io_rated = true;
    CHECK(row_compare(&a, &b, COLUMN_DISK) > 0);
    CHECK(row_compare(&b, &a, COLUMN_NETWORK) < 0);
    a.disk_rate = 10;
    struct proc_row c = a;
    c.disk_rate = 20;
    CHECK(row_compare(&a, &c, COLUMN_DISK) < 0);

    /* the columns: off by default, chosen by their words */
    CHECK((columns_default() & (COLUMN_BIT(COLUMN_DISK) | COLUMN_BIT(COLUMN_NETWORK))) == 0);
    const char *words[] = { "disk", "network" };
    uint32_t shown = columns_from_words(words, 2);
    CHECK(shown & COLUMN_BIT(COLUMN_DISK));
    CHECK(shown & COLUMN_BIT(COLUMN_NETWORK));
    CHECK(shown & COLUMN_BIT(COLUMN_NAME));

    /* the cells: a rate; "-" when not told; nothing while the first
     * sample is the only one */
    char text[64];
    a.disk_rate = 2048;
    a.net_rate = 1000;
    processes_cell_text(&a, COLUMN_DISK, text, sizeof text);
    char want[64];
    format_bytes_rate(2048, want, sizeof want);
    CHECK_STR(text, want);
    processes_cell_text(&a, COLUMN_NETWORK, text, sizeof text);
    format_bits_rate(8000, want, sizeof want);
    CHECK_STR(text, want);
    processes_cell_text(&b, COLUMN_DISK, text, sizeof text);
    CHECK_STR(text, "-");
    struct proc_row first = io_row(3, true, 10, 10);
    processes_cell_text(&first, COLUMN_NETWORK, text, sizeof text);
    CHECK_STR(text, "");
    first.finished = true;
    first.io_known = false;
    processes_cell_text(&first, COLUMN_DISK, text, sizeof text);
    CHECK_STR(text, "");                                /* ended: nothing, not "-" */
}

static void test_json_string(void)
{
    char out[64];
    CHECK_EQ(json_string(out, sizeof out, "plain", SIZE_MAX), 7);
    CHECK_STR(out, "\"plain\"");
    json_string(out, sizeof out, "a\"b\\c\n\x01\x7f", SIZE_MAX);
    CHECK_STR(out, "\"a\\\"b\\\\c\\u000a\\u0001\\u007f\"");
    json_string(out, sizeof out, "caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80", SIZE_MAX);
    CHECK_STR(out, "\"caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80\"");    /* UTF-8 kept */
    json_string(out, sizeof out, "\xFF", SIZE_MAX);
    CHECK_STR(out, "\"\\ufffd\"");
    json_string(out, sizeof out, "\xC0\x80", SIZE_MAX);       /* overlong NUL */
    CHECK_STR(out, "\"\\ufffd\\ufffd\"");
    json_string(out, sizeof out, "\xED\xA0\x80", SIZE_MAX);   /* a surrogate */
    CHECK_STR(out, "\"\\ufffd\\ufffd\\ufffd\"");
    json_string(out, sizeof out, "\xE2\x82", SIZE_MAX);       /* cut short */
    CHECK_STR(out, "\"\\ufffd\\ufffd\"");
    json_string(out, sizeof out, "abc", 2);                   /* the length counts */
    CHECK_STR(out, "\"ab\"");
    /* too small: cut whole, never half an escape, and still quoted */
    CHECK_EQ(json_string(out, 8, "abcdefgh", SIZE_MAX), 7);
    CHECK_STR(out, "\"abcde\"");
    CHECK_EQ(json_string(out, 8, "abc\"def", SIZE_MAX), 7);
    CHECK_STR(out, "\"abc\\\"\"");
    CHECK_EQ(json_string(out, 7, "abc\"def", SIZE_MAX), 5);
    CHECK_STR(out, "\"abc\"");
    CHECK_EQ(json_string(out, 2, "x", SIZE_MAX), 0);
    CHECK_STR(out, "");
}

/* The brackets of a JSON text pair up outside its strings, and every
 * string ends: enough to tell a cut or broken document. */
static bool json_balanced(const char *text)
{
    char stack[16];
    size_t depth = 0;
    bool in_string = false;
    for (const char *p = text; *p != '\0'; p++) {
        if (in_string) {
            if (*p == '\\' && p[1] != '\0')
                p++;
            else if (*p == '"')
                in_string = false;
            else if ((unsigned char)*p < 0x20)
                return false;
            continue;
        }
        if (*p == '"')
            in_string = true;
        else if (*p == '{' || *p == '[') {
            if (depth == sizeof stack)
                return false;
            stack[depth++] = *p == '{' ? '}' : ']';
        } else if (*p == '}' || *p == ']') {
            if (depth == 0 || stack[--depth] != *p)
                return false;
        }
    }
    return depth == 0 && !in_string;
}

/* The JSON document of the scene's made-up machine. */
static void test_json_document(void)
{
    static char doc[384 * 1024];
    size_t n = taskmgr_json(&app.monitor, app.our_uid, doc, sizeof doc);
    CHECK(n > 0);
    CHECK_EQ(strlen(doc), n);
    CHECK(json_balanced(doc));
    static const char start[] = "{\"format\":\"kovalen.taskmgr/1\",";
    CHECK(strncmp(doc, start, sizeof start - 1) == 0);
    CHECK(strstr(doc, "\"cpu\":{\"count\":4,\"percent\":24.0,\"per_cpu\":[41.2,18.8,9.5,26.3]")
          != NULL);
    CHECK(strstr(doc, "{\"pid\":109,\"parent\":105,\"name\":\"spin\",\"user\":\"alice\","
                      "\"uid\":1000,\"group\":\"yours\",\"state\":\"running\","
                      "\"cpu_percent\":24.7,") != NULL);
    CHECK(strstr(doc, "\"network_bits_per_s\":7372800,\"memory_band\":\"background\"}")
          != NULL);
    CHECK(strstr(doc, "\"kind\":\"init\"") != NULL);
    const char *initk = strstr(doc, "\"name\":\"initk\"");
    const char *band = initk != NULL ? strstr(initk, "\"memory_band\":") : NULL;
    static const char system_band[] = "\"memory_band\":\"system\"";
    CHECK(band != NULL && strncmp(band, system_band, sizeof system_band - 1) == 0);
    /* a band the kernel didn't give: null */
    app.monitor.rows[8].band_known = false;
    CHECK(taskmgr_json(&app.monitor, app.our_uid, doc, sizeof doc) > 0);
    CHECK(strstr(doc, "\"network_bits_per_s\":7372800,\"memory_band\":null}") != NULL);
    app.monitor.rows[8].band_known = true;
    CHECK(taskmgr_json(&app.monitor, app.our_uid, doc, sizeof doc) > 0);
    /* another account's traffic: null (not told), never 0 */
    const char *securityk = strstr(doc, "\"name\":\"securityk\"");
    CHECK(securityk != NULL);
    const char *traffic = securityk != NULL ? strstr(securityk, "\"disk_bytes_per_s\":")
                                            : NULL;
    CHECK(traffic != NULL && strncmp(traffic, "\"disk_bytes_per_s\":null", 23) == 0);
    CHECK(strstr(doc, "\"kind\":\"init\"") != NULL);
    CHECK(strstr(doc, "\"kind\":\"service\"") != NULL);
    /* a buffer too small: nothing, never a cut document */
    static char small[512];
    CHECK_EQ(taskmgr_json(&app.monitor, app.our_uid, small, sizeof small), 0);
    CHECK_STR(small, "");
    /* a name with quotes and a control character stays one string */
    struct proc_row keep = app.monitor.rows[8];
    strlcpy(app.monitor.rows[8].name, "sp\"in\x01", sizeof app.monitor.rows[8].name);
    n = taskmgr_json(&app.monitor, app.our_uid, doc, sizeof doc);
    CHECK(n > 0 && json_balanced(doc));
    CHECK(strstr(doc, "\"name\":\"sp\\\"in\\u0001\"") != NULL);
    app.monitor.rows[8] = keep;
}

/* On this machine: each program's traffic when asked for (K14 says the
 * kernel tells our own), what asking costs, and Run new task's refusals
 * (none of them starts anything). */
static void test_live(void)
{
    static struct monitor live;
    memset(&live, 0, sizeof live);
    /* What asking costs: ten whole samples each way, by the clock. */
    uint64_t t0 = uptime_ns();
    for (int i = 0; i < 10; i++)
        monitor_sample(&live);
    uint64_t t1 = uptime_ns();
    live.want_io = true;
    for (int i = 0; i < 10; i++)
        monitor_sample(&live);
    uint64_t t2 = uptime_ns();
    sleep_ms(50);
    monitor_sample(&live);
    uint64_t plain = (t1 - t0) / 10000, asked = (t2 - t1) / 10000;
    const struct proc_row *self = NULL;
    for (size_t i = 0; i < live.row_count; i++)
        if (live.rows[i].pid == getpid())
            self = &live.rows[i];
    CHECK(self != NULL);
    if (self != NULL) {
        CHECK(self->io_known);
        CHECK(self->io_rated);
    }
    printf("taskmgr selftest: a whole sample took %lu us, %lu us with each program's "
           "traffic (%zu programs)\n", (unsigned long)plain, (unsigned long)asked,
           live.row_count);

    char why[160];
    bool was_scene = app.scene;
    app.scene = false;
    CHECK(app_run_command("no-such-program-here", why, sizeof why) == -ENOENT);
    CHECK_STR(why, "there is no program /bin/no-such-program-here");
    CHECK(app_run_command("initk", why, sizeof why) == -EINVAL);
    CHECK(strstr(why, "part of the system") != NULL);
    CHECK(app_run_command("notepad \"open", why, sizeof why) == -EINVAL);
    CHECK_STR(why, "a quote is not closed");
    CHECK(app_run_command("../bin/x", why, sizeof why) == -EINVAL);
    CHECK(app_run_command("   ", why, sizeof why) == -EINVAL);
    /* K539 final review: as root, the rules are the root dialog's - a
     * command it will refuse goes to it all the same (it shows the rule
     * and the kernel logs it); only what Run can't read stays here. In a
     * scene the request is noted instead of asked. */
    app.scene = true;
    static const char *const to_dialog[][2] = {
        { "/tmp/x", "/tmp/x" },
        { "/InstalledApps/snake/snake", "/InstalledApps/snake/snake" },
        { "portalk", "/bin/portalk" },
        { "lua /tmp/x.lua", "/bin/lua /tmp/x.lua" },
        { "kosh -c ls", "/bin/kosh -c ls" },
        { "taskmgr --golden-out /bin", "/bin/taskmgr --golden-out /bin" },
        { "service list", "/bin/service list" },
        { "files a\xE2\x80\xAE" "b", "/bin/files a\xE2\x80\xAE" "b" },
        { "sysmon", "/bin/sysmon" },
    };
    for (size_t i = 0; i < sizeof to_dialog / sizeof to_dialog[0]; i++) {
        app.root_request = 0;
        why[0] = '\0';
        CHECK(app_run_command_as_root(to_dialog[i][0], why, sizeof why) == 1);
        CHECK_STR(app.root_command, to_dialog[i][1]);
    }
    /* Asked already: refused here (no second dialog). */
    CHECK(app_run_command_as_root("sysmon", why, sizeof why) == -EBUSY);
    app.root_request = 0;
    app.root_command[0] = '\0';
    app.scene_log[0] = '\0';
    app.scene = false;
    CHECK(app_run_command_as_root("/bin/../tmp/x", why, sizeof why) == -EINVAL);
    CHECK(app_run_command_as_root("initk", why, sizeof why) == -EINVAL);
    CHECK(strstr(why, "part of the system") != NULL);
    CHECK(app_run_command_as_root("notepad \"x", why, sizeof why) == -EINVAL);
    /* A program run as administrator (a root task): Run new task and
     * adding a startup app are off, said why - the kernel would refuse
     * what they start anyway. */
    app.root_task = true;
    CHECK(app_run_command("sysmon", why, sizeof why) == -EPERM);
    CHECK(strstr(why, ROOT_TASK_NOT_HERE) != NULL);
    CHECK(app_run_command_as_root("sysmon", why, sizeof why) == -EPERM);
    CHECK(strstr(why, ROOT_TASK_NOT_HERE) != NULL);
    CHECK(startup_add_command("notepad", why, sizeof why) == -EPERM);
    CHECK(strstr(why, ROOT_TASK_NOT_HERE) != NULL);
    app.root_task = false;
    /* A command-line tool started: its output isn't shown, said plainly. */
    app.root_request = 3;
    strlcpy(app.root_command, "/bin/service restart netk", sizeof app.root_command);
    app_root_run_answer(0);
    CHECK_STR(app.message, "Started service as root. Its output isn't shown here; to see it, "
                           "use sudo in a terminal.");
    /* The answers, each said in words. */
    static const struct { int status; const char *words; } answers[] = {
        { -ECANCELED, "password was not given" }, { -EPERM, "refused it and said which rule" },
        { -EAGAIN, "wait a moment" }, { -EBUSY, "another root dialog" },
        { -EIO, "Not started as root" },
    };
    for (size_t i = 0; i < sizeof answers / sizeof answers[0]; i++) {
        app.root_request = 3;
        app_root_run_answer(answers[i].status);
        CHECK(strstr(app.message, answers[i].words) != NULL);
        CHECK_EQ(app.root_request, 0);
    }
    app.scene = was_scene;
}

/* ------------------------------------------------------------ the window -- */

/*
 * The window as a person (and an agent) uses it, without a screen
 * (kui_app_*, scene.c's made-up machine): the rail and the page keys, the
 * table's keys and clicks, sorting, the column menu from a right-click on
 * a heading, typing to search, the process menu by keyboard and by
 * right-click, End task with its confirmation (Esc, then Enter), the
 * Properties box (Enter closes it), the Performance cards, the Services
 * and Startup apps pages, the Settings page's radios, and Ctrl+Q. In a
 * scene nothing reaches the system: main.c writes what it would have
 * done into app.scene_log, and the checks read it.
 */
static uint64_t win_time = 1000;

static void win_step(kui_app *a)
{
    win_time += 20;
    scene_step(a, win_time);
}

/* The state changed by the test itself (no update ran): a message update
 * ignores, so kui describes the next frame from it. */
static void win_redraw(kui_app *a)
{
    struct kui_msg nothing = { .size = sizeof nothing, .msg = 0 };
    kui_app_deliver(a, &nothing);
    win_step(a);
    win_step(a);
}

static void win_key(kui_app *a, uint32_t key, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = mods };
    kui_app_event(a, &e);
    win_step(a);
    win_step(a);                        /* app_focus_later's timer */
}

static void win_text(kui_app *a, const char *text)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)strlen(text) };
    kui_app_event(a, &e);
    win_step(a);
    win_step(a);
}

static void win_click_at(kui_app *a, int32_t x, int32_t y, uint32_t button)
{
    static const uint32_t kinds[] = { KUI_EV_POINTER_MOVE, KUI_EV_POINTER_DOWN,
                                      KUI_EV_POINTER_UP };
    for (size_t i = 0; i < 3; i++) {
        win_time += 400;                /* never a double-click */
        struct kui_event e = { .size = sizeof e, .kind = kinds[i], .x = x, .y = y,
                               .button = button, .time_ms = win_time };
        kui_app_event(a, &e);
        win_step(a);
    }
}

static bool win_click(kui_app *a, kui_id id, uint32_t button)
{
    struct gfx_rect r = { 0 };
    if (!kui_rect_of(kui_app_ui(a), id, &r) || r.w <= 0 || r.h <= 0)
        return false;
    win_click_at(a, r.x + r.w / 2, r.y + r.h / 2, button);
    return true;
}

static int win_act(kui_app *a, kui_id id, int what, enum kui_source source)
{
    int r = kui_act(kui_app_ui(a), id, what, source, source == KUI_SOURCE_AGENT ? 7 : 0);
    win_step(a);
    win_step(a);
    return r;
}

static kui_id win_id(const char *const *path, size_t count, const char *key, long n)
{
    kui_id id = view_id(path, count);
    return kui_child_id(id, n < 0 ? kui_key(key) : kui_key_n(key, (uint64_t)n));
}

static kui_id layer_item(const char *layer, long generation, const char *key, long n)
{
    kui_id id = kui_child_id(app_root_id(), generation < 0 ? kui_key(layer)
                                                           : kui_key_n(layer, (uint64_t)generation));
    return kui_child_id(id, n < 0 ? kui_key(key) : kui_key_n(key, (uint64_t)n));
}

static const char *const rail_path[] = { "tm", "body", "rail", "items" };
static const char *const header_path[] = { "tm", "body", "content", "header" };
static const char *const heads_path[] = { "tm", "body", "content", "page", "processes",
                                          "heads" };
static const char *const settings_speed_path[] = { "tm", "body", "content", "page",
                                                   "settings", "sections", "left", "speed" };

/* Whether the scene's log has the entry `what` (whole: "end 109" is not
 * "suspend 109"). */
static bool log_has(const char *what)
{
    size_t n = strlen(what);
    for (const char *p = app.scene_log; (p = strstr(p, what)) != NULL; p++)
        if ((p == app.scene_log || p[-1] == ';') && (p[n] == '\0' || p[n] == ';'))
            return true;
    return false;
}

static void test_window(void)
{
    kui_app *a = NULL;
    int r = scene_open(&a);
    CHECK_EQ(r, 0);
    if (r < 0)
        return;
    kui_ui *ui = kui_app_ui(a);
    win_step(a);
    test_json_document();
    CHECK_EQ(app.page, PAGE_PROCESSES);
    CHECK(app.view_count > 9);          /* nine programs, the groups, the kernel */
    CHECK(app.body_w > 600 && app.body_h > 400);

    /* the rail: a click on Performance, Ctrl+Tab on to Services, Ctrl+1 back */
    CHECK(win_click(a, win_id(rail_path, 4, "page", PAGE_PERFORMANCE), 1));
    CHECK_EQ(app.page, PAGE_PERFORMANCE);
    win_key(a, KUI_KEY_TAB, KUI_MOD_CTRL);
    CHECK_EQ(app.page, PAGE_SERVICES);
    win_key(a, KUI_KEY_TAB, KUI_MOD_CTRL | KUI_MOD_SHIFT);
    CHECK_EQ(app.page, PAGE_PERFORMANCE);
    win_key(a, '1', KUI_MOD_CTRL);
    CHECK_EQ(app.page, PAGE_PROCESSES);

    /* the table: a click selects spin; Down moves on; End task follows */
    kui_id list = processes_list_id();
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 109)), 1));
    CHECK_EQ(app.selected_pid, 109);
    CHECK_EQ(kui_focused(ui), list);
    win_key(a, KUI_KEY_HOME, 0);
    CHECK(app.selected_pid != 109 || app.focus_header >= 0);
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 109)), 1));

    /* sorting: a heading's click, again reverses; Ctrl+Up ascending */
    CHECK(win_click(a, win_id(heads_path, 6, "head", COLUMN_CPU), 1));
    CHECK_EQ(app.sort_key, COLUMN_CPU);
    CHECK(app.sort_descending);
    CHECK(win_click(a, win_id(heads_path, 6, "head", COLUMN_CPU), 1));
    CHECK(!app.sort_descending);
    CHECK_EQ(app.selected_pid, 109);    /* the selection is a pid: it follows */

    /* a heading's edge (K538): the person drags it, the column and the
     * cells under it follow; an agent sets a width by value; a
     * double-click gives the usual width back */
    {
        kui_id edge = win_id(heads_path, 6, "edge", COLUMN_CPU);
        struct gfx_rect er = { 0 }, cell_before = { 0 }, cell_after = { 0 };
        CHECK(kui_rect_of(ui, edge, &er) && er.w > 0);
        kui_id cell = kui_child_id(kui_child_id(list, kui_key_n("pid", 109)),
                                   kui_key_n("c", COLUMN_MEMORY));
        CHECK(kui_rect_of(ui, cell, &cell_before));
        int32_t x = er.x + er.w / 2, y = er.y + er.h / 2;
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_POINTER_MOVE, .x = x, .y = y,
                               .button = 1 };
        static const uint32_t steps[] = { KUI_EV_POINTER_MOVE, KUI_EV_POINTER_DOWN,
                                          KUI_EV_POINTER_MOVE, KUI_EV_POINTER_UP };
        for (size_t i = 0; i < 4; i++) {
            win_time += 400;
            e.kind = steps[i];
            e.x = i >= 2 ? x + 30 : x;
            e.time_ms = win_time;
            kui_app_event(a, &e);
            win_step(a);
        }
        win_step(a);
        CHECK(app.column_widths[COLUMN_CPU] > column_info[COLUMN_CPU].width);
        CHECK(kui_rect_of(ui, cell, &cell_after));
        CHECK(cell_after.x > cell_before.x);    /* Memory moved right with the edge */
        CHECK_EQ(kui_act_value(ui, edge, 130, KUI_SOURCE_AGENT, 7), 0);
        win_step(a);
        win_step(a);
        CHECK_EQ(app.column_widths[COLUMN_CPU], 130);
        struct gfx_rect cpu_cell = { 0 };
        CHECK(kui_rect_of(ui, kui_child_id(kui_child_id(list, kui_key_n("pid", 109)),
                                           kui_key_n("c", COLUMN_CPU)), &cpu_cell));
        CHECK_EQ(cpu_cell.w, 130 * (int32_t)(kui_scale(ui) ? kui_scale(ui) : 100) / 100);
        CHECK_EQ(kui_act_value(ui, edge, 5, KUI_SOURCE_AGENT, 7), 0);
        win_step(a);
        CHECK(app.column_widths[COLUMN_CPU] >= COLUMN_MIN_WIDTH);
        /* a double-click: two presses close together */
        CHECK(kui_rect_of(ui, edge, &er));
        for (int k = 0; k < 2; k++) {
            win_time += 100;
            struct kui_event down = { .size = sizeof down, .kind = KUI_EV_POINTER_DOWN,
                                      .x = er.x + er.w / 2, .y = er.y + er.h / 2, .button = 1,
                                      .time_ms = win_time };
            struct kui_event up = down;
            up.kind = KUI_EV_POINTER_UP;
            kui_app_event(a, &down);
            kui_app_event(a, &up);
            win_step(a);
        }
        win_step(a);
        /* K750: fitted to its widest cell (the heading "CPU" or a value
         * like "12.5%"), within the limits */
        int32_t fit = processes_fit_width(COLUMN_CPU);
        CHECK(fit >= COLUMN_MIN_WIDTH && fit <= COLUMN_MAX_WIDTH);
        CHECK_EQ(app.column_widths[COLUMN_CPU], fit);
        /* Name too, never under its minimum */
        CHECK(processes_fit_width(COLUMN_NAME) >= NAME_MIN_WIDTH);
        /* Reset columns forgets every width too */
        app.column_widths[COLUMN_MEMORY] = 120;
        app_reset_columns();
        CHECK_EQ(app.column_widths[COLUMN_MEMORY], 0);
    }

    /* a right-click on a heading: the column menu; PID hidden, then shown */
    CHECK(win_click(a, win_id(heads_path, 6, "head", COLUMN_NAME), 3));
    CHECK_EQ(app.menu, MENU_COLUMNS);
    bool had_pid = (app.columns & COLUMN_BIT(COLUMN_PID)) != 0;
    CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "col", COLUMN_PID),
                     KUI_ACT_PRESS, KUI_SOURCE_PERSON), 0);
    CHECK_EQ(app.menu, MENU_NONE);
    CHECK_EQ((app.columns & COLUMN_BIT(COLUMN_PID)) != 0, !had_pid);
    app_toggle_column(COLUMN_PID);
    /* an agent asks for the same menu (KUI_ASKS_MENU): the same answer */
    CHECK_EQ(win_act(a, win_id(heads_path, 6, "head", COLUMN_CPU), KUI_ACT_MENU,
                     KUI_SOURCE_AGENT), 0);
    CHECK_EQ(app.menu, MENU_COLUMNS);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK_EQ(app.menu, MENU_NONE);

    /* the menu by keyboard (Shift+F10 on the table), Suspend from it */
    CHECK_EQ(win_act(a, list, KUI_ACT_FOCUS, KUI_SOURCE_PERSON), 0);
    win_key(a, KUI_KEY_F10, KUI_MOD_SHIFT);
    CHECK_EQ(app.menu, MENU_PROCESS);
    CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "act", ACT_SUSPEND),
                     KUI_ACT_PRESS, KUI_SOURCE_PERSON), 0);
    CHECK(log_has("suspend 109"));
    CHECK_STR(app.message, "spin (PID 109) is suspended: it uses no processor time until "
                           "you resume it.");
    /* a right-click on notepad: selected, its menu; Esc closes it */
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 107)), 3));
    CHECK_EQ(app.selected_pid, 107);
    CHECK_EQ(app.menu, MENU_PROCESS);
    /* audit 17 M1: an agent may open the menu and copy, never suspend,
     * re-prioritise or close another program: kui refuses the person-only
     * items, and update refuses a message that isn't the person's */
    CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "act", ACT_SUSPEND),
                     KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);
    CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "act", ACT_CLOSE_WINDOW),
                     KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);
    CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "sub", SUBMENU_PRIORITY),
                     KUI_ACT_PRESS, KUI_SOURCE_AGENT), 0);          /* opening is looking */
    CHECK_EQ(app.submenu, SUBMENU_PRIORITY);
    CHECK_EQ(win_act(a, kui_child_id(kui_child_id(app_root_id(), kui_key("submenu")),
                                     kui_key_n("act", ACT_PRIORITY_LOW)),
                     KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);
    CHECK(!log_has("suspend 107") && !log_has("priority 107 1"));
    for (int k = 0; k < ACT_COUNT; k++) {
        if (!action_person_only((enum proc_action)k))
            continue;
        struct kui_msg forged = { .size = sizeof forged, .msg = MSG_PROC_ACTION, .value = k,
                                  .source = KUI_SOURCE_AGENT, .agent = 7 };
        app.message[0] = '\0';
        CHECK(menus_update(&forged));
        CHECK(strstr(app.message, "Only the person can") != NULL);
    }
    CHECK(!log_has("suspend 107") && !log_has("priority 107 1") && !log_has("priority 107 0"));
    win_redraw(a);
    CHECK(action_person_only(ACT_SUSPEND) && action_person_only(ACT_RESUME) &&
          action_person_only(ACT_PRIORITY_IDLE) && action_person_only(ACT_PRIORITY_HIGH) &&
          action_person_only(ACT_CLOSE_WINDOW));
    CHECK(!action_person_only(ACT_COPY_PID) && !action_person_only(ACT_PROPERTIES) &&
          !action_person_only(ACT_END_TASK));   /* End asks; its End is the person's */
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 107)), 3));
    CHECK_EQ(app.menu, MENU_PROCESS);
    CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "act", ACT_SUSPEND),
                     KUI_ACT_PRESS, KUI_SOURCE_PERSON), 0);
    CHECK(log_has("suspend 107"));
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 107)), 3));
    CHECK_EQ(app.menu, MENU_PROCESS);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK_EQ(app.menu, MENU_NONE);

    /* audit 17 M3, L1: a service's process is never ended from here (Go
     * to service instead, initk's way), process 1 neither; each says why */
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 103)), 3));     /* netk */
    CHECK_EQ(app.selected_pid, 103);
    CHECK_EQ(app.menu, MENU_PROCESS);
    CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "act", ACT_END_TASK),
                     KUI_ACT_PRESS, KUI_SOURCE_PERSON), -EPERM);        /* greyed out */
    CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "act", ACT_GO_TO_SERVICE),
                     KUI_ACT_PRESS, KUI_SOURCE_PERSON), 0);
    CHECK_EQ(app.page, PAGE_SERVICES);
    CHECK_STR(app.service_selected, "netk");
    win_key(a, '1', KUI_MOD_CTRL);
    CHECK_EQ(app.page, PAGE_PROCESSES);
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 103)), 1));
    win_key(a, KUI_KEY_DELETE, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);                          /* not asked */
    CHECK(strstr(app.message, "system service") != NULL);
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 101)), 1));     /* initk */
    win_key(a, KUI_KEY_DELETE, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);
    CHECK(strstr(app.message, "Process 1 (initk)") != NULL);
    CHECK(!log_has("end 103") && !log_has("end 101"));

    /* End task: Del asks; Esc keeps it; an agent can't press End; Enter ends */
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 109)), 1));
    win_key(a, KUI_KEY_DELETE, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_END);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);
    CHECK(!log_has("end 109"));
    CHECK(win_click(a, win_id(header_path, 4, "end", -1), 1));     /* the End task button */
    CHECK_EQ(dialog_open_kind(), DIALOG_END);
    uint32_t generation = 0;
    for (uint32_t g = 0; g < 64; g++) {
        struct gfx_rect rect;
        if (kui_rect_of(ui, kui_child_id(app_root_id(), kui_key_n("dialog", g)), &rect))
            generation = g;
    }
    kui_id end_button = kui_child_id(layer_item("dialog", generation, "buttons", -1),
                                     kui_key("first"));
    CHECK_EQ(win_act(a, end_button, KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);
    CHECK_EQ(dialog_open_kind(), DIALOG_END);
    CHECK(!log_has("end 109"));
    win_key(a, KUI_KEY_ENTER, 0);       /* the keys start on End */
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);
    CHECK(log_has("end 109"));
    CHECK_STR(app.message, "spin (PID 109) was ended.");

    /* Properties: Alt+Enter; the keys on Close, so Enter closes it */
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 107)), 1));
    win_key(a, KUI_KEY_ENTER, KUI_MOD_ALT);
    CHECK_EQ(dialog_open_kind(), DIALOG_PROPERTIES);
    CHECK_EQ(kui_focused(ui), dialog_default_id());
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);

    /* Run new task: Ctrl+N opens it with the keys in the field; an agent
     * can type there but never run it (the button, Enter); a bad line
     * says why; the person's Enter runs it */
    win_key(a, 'n', KUI_MOD_CTRL);
    CHECK_EQ(dialog_open_kind(), DIALOG_RUN);
    generation = 0;
    for (uint32_t g = 0; g < 64; g++) {
        struct gfx_rect rect;
        if (kui_rect_of(ui, kui_child_id(app_root_id(), kui_key_n("dialog", g)), &rect))
            generation = g;
    }
    kui_id field = layer_item("dialog", generation, "command", -1);
    kui_id run_button = kui_child_id(layer_item("dialog", generation, "buttons", -1),
                                     kui_key("first"));
    CHECK_EQ(kui_focused(ui), field);
    static const char typed[] = "notepad /home/alice/todo.txt";
    CHECK_EQ(kui_act_text(ui, field, typed, sizeof typed - 1, KUI_SOURCE_AGENT, 7), 0);
    win_step(a);
    CHECK_EQ(win_act(a, run_button, KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);
    win_act(a, field, KUI_ACT_PRESS, KUI_SOURCE_AGENT);     /* refused, or no submit */
    CHECK(!log_has("run /bin/notepad"));
    CHECK_EQ(dialog_open_kind(), DIALOG_RUN);
    CHECK_EQ(kui_act_text(ui, field, "notepad \"x", 10, KUI_SOURCE_PERSON, 0), 0);
    win_step(a);
    CHECK_EQ(win_act(a, field, KUI_ACT_FOCUS, KUI_SOURCE_PERSON), 0);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_RUN);            /* refused: stays, says why */
    struct gfx_rect problem_rect;
    CHECK(kui_rect_of(ui, layer_item("dialog", generation, "problem", -1), &problem_rect));
    CHECK(!log_has("run /bin/notepad"));
    CHECK_EQ(kui_act_text(ui, field, typed, sizeof typed - 1, KUI_SOURCE_PERSON, 0), 0);
    win_step(a);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);
    CHECK(log_has("run /bin/notepad"));
    CHECK_STR(app.message, "Started notepad /home/alice/todo.txt.");
    /* K539: "Create this task with administrative privileges" - the
     * person's box; the line goes to the system's root dialog (in the
     * scene: noted), never run here; only the boot image's /bin programs;
     * the dialog's answer is said */
    win_key(a, 'n', KUI_MOD_CTRL);
    CHECK_EQ(dialog_open_kind(), DIALOG_RUN);
    generation = 0;
    for (uint32_t g = 0; g < 64; g++) {
        struct gfx_rect rect;
        if (kui_rect_of(ui, kui_child_id(app_root_id(), kui_key_n("dialog", g)), &rect))
            generation = g;
    }
    field = layer_item("dialog", generation, "command", -1);
    kui_id admin = layer_item("dialog", generation, "admin", -1);
    struct gfx_rect admin_rect;
    CHECK(kui_rect_of(ui, admin, &admin_rect) && admin_rect.w > 0);
    CHECK_EQ(win_act(a, admin, KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);  /* the person's */
    CHECK_EQ(win_act(a, admin, KUI_ACT_PRESS, KUI_SOURCE_PERSON), 0);
    static const char as_root[] = "sysmon";
    /* A line Run can't read is refused here, the reason said (a command
     * the root dialog's rules refuse goes to the dialog: test_live). */
    CHECK_EQ(kui_act_text(ui, field, "/tmp/../evil", 12, KUI_SOURCE_PERSON, 0), 0);
    win_step(a);
    CHECK_EQ(win_act(a, field, KUI_ACT_FOCUS, KUI_SOURCE_PERSON), 0);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_RUN);
    CHECK(!log_has("run as root /tmp"));
    CHECK(kui_rect_of(ui, layer_item("dialog", generation, "problem", -1), &problem_rect));
    CHECK_EQ(kui_act_text(ui, field, as_root, sizeof as_root - 1, KUI_SOURCE_PERSON, 0), 0);
    win_step(a);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);
    CHECK(log_has("run as root /bin/sysmon"));
    CHECK(!log_has("run /bin/sysmon"));                  /* never run by Task Manager */
    CHECK(strstr(app.message, "root's password") != NULL);
    CHECK(app.root_request > 0);
    app_root_run_answer(0);
    CHECK_STR(app.message, "Started /bin/sysmon as root.");
    CHECK_EQ(app.root_request, 0);
    /* reopened, the box starts unticked: as root is chosen each time, so
     * the same line now runs as the person */
    win_key(a, 'n', KUI_MOD_CTRL);
    CHECK_EQ(dialog_open_kind(), DIALOG_RUN);
    for (uint32_t g = 0; g < 64; g++) {
        struct gfx_rect rect;
        if (kui_rect_of(ui, kui_child_id(app_root_id(), kui_key_n("dialog", g)), &rect))
            generation = g;
    }
    field = layer_item("dialog", generation, "command", -1);
    CHECK_EQ(kui_act_text(ui, field, as_root, sizeof as_root - 1, KUI_SOURCE_PERSON, 0), 0);
    win_step(a);
    CHECK_EQ(win_act(a, field, KUI_ACT_FOCUS, KUI_SOURCE_PERSON), 0);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);
    CHECK(log_has("run /bin/sysmon"));
    CHECK_EQ(app.root_request, 0);

    /* the header's button opens it too; Esc closes it */
    CHECK(win_click(a, win_id(header_path, 4, "run", -1), 1));
    CHECK_EQ(dialog_open_kind(), DIALOG_RUN);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);

    /* the Disk and Network columns: chosen from the column menu, their
     * cells show the scene's traffic ("-" for the services: not told) */
    CHECK(win_click(a, win_id(heads_path, 6, "head", COLUMN_NAME), 3));
    CHECK_EQ(app.menu, MENU_COLUMNS);
    CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "col", COLUMN_NETWORK),
                     KUI_ACT_PRESS, KUI_SOURCE_PERSON), 0);
    CHECK(app.columns & COLUMN_BIT(COLUMN_NETWORK));
    struct gfx_rect head_rect;
    CHECK(kui_rect_of(ui, win_id(heads_path, 6, "head", COLUMN_NETWORK), &head_rect));
    CHECK(win_click(a, win_id(heads_path, 6, "head", COLUMN_NETWORK), 1));
    CHECK_EQ(app.sort_key, COLUMN_NETWORK);
    app_toggle_column(COLUMN_NETWORK);
    app.sort_key = COLUMN_NAME;
    app.sort_descending = false;
    processes_refresh_view();
    win_step(a);

    /* K835, the memory band in Properties: notepad (Apps) offers "Move to
     * Background", which an agent may press too; spin (Background) offers
     * "Move to Apps", the person's only; the Task Manager (In front) and
     * initk (System) offer no change and say why */
    static const struct { int64_t pid; const char *key; } band_rows[] = {
        { 107, "band-background" }, { 109, "band-apps" }, { 108, "band-fixed" },
        { 101, "band-fixed" },
    };
    for (size_t k = 0; k < sizeof band_rows / sizeof band_rows[0]; k++) {
        dialog_properties(band_rows[k].pid);
        win_step(a);
        win_step(a);
        CHECK_EQ(dialog_open_kind(), DIALOG_PROPERTIES);
        uint32_t g = 0;
        for (uint32_t t = 0; t < 64; t++) {
            struct gfx_rect rect;
            if (kui_rect_of(ui, kui_child_id(app_root_id(), kui_key_n("dialog", t)), &rect))
                g = t;
        }
        kui_id band_row = layer_item("dialog", g, "band", -1);
        kui_id control = kui_child_id(band_row, kui_key(band_rows[k].key));
        struct gfx_rect rect;
        CHECK(kui_rect_of(ui, control, &rect));
        if (band_rows[k].pid == 107) {
            CHECK(win_act(a, control, KUI_ACT_PRESS, KUI_SOURCE_AGENT) >= 0);
            CHECK(log_has("band 107 3"));
            CHECK(strstr(app.message, "is in Background now") != NULL);
        } else if (band_rows[k].pid == 109) {
            CHECK_EQ(win_act(a, control, KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);
            CHECK(!log_has("band 109 2"));
            CHECK(win_act(a, control, KUI_ACT_PRESS, KUI_SOURCE_PERSON) >= 0);
            CHECK(log_has("band 109 2"));
            CHECK(strstr(app.message, "is in Apps now") != NULL);
        } else {
            CHECK(!kui_rect_of(ui, kui_child_id(band_row, kui_key("band-background")), &rect));
            CHECK(!kui_rect_of(ui, kui_child_id(band_row, kui_key("band-apps")), &rect));
        }
        win_key(a, KUI_KEY_ESCAPE, 0);     /* closed as the person closes it */
        CHECK_EQ(dialog_open_kind(), DIALOG_NONE);
    }

    /* type to search: the box takes the text, the table shows spin only */
    CHECK_EQ(win_act(a, list, KUI_ACT_FOCUS, KUI_SOURCE_PERSON), 0);
    win_text(a, "sp");
    CHECK_STR(app.filter, "sp");
    CHECK_EQ(kui_focused(ui), view_search_id());
    size_t programs = 0;
    for (size_t i = 0; i < app.view_count; i++)
        if (VIEW_IS_ROW(app.view[i]))
            programs++;
    CHECK_EQ(programs, 1);
    CHECK_EQ(kui_act_text(ui, view_search_id(), "", 0, KUI_SOURCE_PERSON, 0), 0);
    win_step(a);
    CHECK_STR(app.filter, "");

    /* ending ourselves closes the window (written down: "quit") */
    CHECK(win_click(a, kui_child_id(list, kui_key_n("pid", 108)), 1));
    win_key(a, KUI_KEY_DELETE, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_END);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK(log_has("quit"));
    CHECK(!log_has("end 108"));

    /* audit 17 L3: an adapter's title says Wi-Fi for a wireless one */
    {
        char title[32];
        CHECK(app.monitor.adapter_count >= 1);
        adapter_title(0, title, sizeof title);
        CHECK_STR(title, "Ethernet");
        app.monitor.adapters[0].info.flags |= NET_ADAPTER_WIRELESS;
        adapter_title(0, title, sizeof title);
        CHECK_STR(title, "Wi-Fi");
        if (app.monitor.adapter_count < NET_ADAPTERS_MAX) {
            size_t k = app.monitor.adapter_count;
            app.monitor.adapters[k] = app.monitor.adapters[0];
            adapter_title((uint32_t)k, title, sizeof title);
            CHECK_STR(title, "Wi-Fi 2");
            app.monitor.adapters[k].info.flags &= ~NET_ADAPTER_WIRELESS;
            adapter_title((uint32_t)k, title, sizeof title);
            CHECK_STR(title, "Ethernet");
        }
        app.monitor.adapters[0].info.flags &= ~NET_ADAPTER_WIRELESS;
    }

    /* Performance: Down on the cards picks Memory */
    win_key(a, '2', KUI_MOD_CTRL);
    CHECK_EQ(app.page, PAGE_PERFORMANCE);
    CHECK_EQ(win_act(a, performance_cards_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON), 0);
    win_key(a, KUI_KEY_DOWN, 0);
    CHECK_EQ(app.perf_selected, 1);

    /* Services: a click selects diskk; Start is refused for a user, saying why */
    win_key(a, '3', KUI_MOD_CTRL);
    CHECK_EQ(app.page, PAGE_SERVICES);
    CHECK(win_click(a, kui_child_id(services_list_id(), kui_key_n("service", 4)), 1));
    CHECK_STR(app.service_selected, "diskk");
    app.message[0] = '\0';
    services_do(SERVICE_START);
    win_step(a);
    CHECK(app.message[0] != '\0');
    CHECK(!services_sending());

    /* Startup apps: the switch says it can't save in a scene (no file) */
    win_key(a, '4', KUI_MOD_CTRL);
    CHECK_EQ(app.page, PAGE_STARTUP);
    app.message[0] = '\0';
    win_key(a, KUI_KEY_INSERT, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_ADD);
    /* audit 17 H1: a startup app runs at every login with the person's
     * rights, so only the person adds, removes or switches one. An agent
     * may fill in the box (for the person to read), never press Add or
     * submit it; a forged message is refused in update too. */
    for (uint32_t g = 0; g < 64; g++) {
        struct gfx_rect rect;
        if (kui_rect_of(ui, kui_child_id(app_root_id(), kui_key_n("dialog", g)), &rect))
            generation = g;
    }
    field = layer_item("dialog", generation, "command", -1);
    kui_id add_button = kui_child_id(layer_item("dialog", generation, "buttons", -1),
                                     kui_key("first"));
    CHECK_EQ(kui_act_text(ui, field, "notepad", 7, KUI_SOURCE_AGENT, 7), 0);
    win_step(a);
    CHECK_STR(dialog_command(), "notepad");
    CHECK_EQ(win_act(a, add_button, KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);
    CHECK_EQ(dialog_open_kind(), DIALOG_ADD);
    {
        struct kui_msg forged = { .size = sizeof forged, .msg = MSG_DLG_FIELD,
                                  .value = KUI_EDIT_SUBMIT, .source = KUI_SOURCE_AGENT,
                                  .agent = 7 };
        CHECK(dialog_update(&forged));
        CHECK_STR(dialog_problem(), "Only the person can add a startup app from here.");
        forged.msg = MSG_DLG_OK;
        forged.value = 0;
        dialog_problem_clear();
        CHECK(dialog_update(&forged));
        CHECK_STR(dialog_problem(), "Only the person can add a startup app from here.");
        CHECK_EQ(dialog_open_kind(), DIALOG_ADD);
    }
    /* Audit 17 review M-3 (K1693): the person's Add acts on what the box
     * showed. An agent's text queued in the same turn as the person's
     * press (no frame between) refuses the press, saying so; once a
     * frame has shown it, the person's press acts on it. */
    {
        struct kui_msg typed = { .size = sizeof typed, .msg = MSG_DLG_FIELD,
                                 .value = KUI_EDIT_CHANGED, .text = "a", .text_len = 1,
                                 .source = KUI_SOURCE_PERSON };
        CHECK(dialog_update(&typed));
        win_redraw(a);
        struct kui_msg evil = { .size = sizeof evil, .msg = MSG_DLG_FIELD,
                                .value = KUI_EDIT_CHANGED, .text = "evil", .text_len = 4,
                                .source = KUI_SOURCE_AGENT, .agent = 7 };
        struct kui_msg ok = { .size = sizeof ok, .msg = MSG_DLG_OK,
                              .source = KUI_SOURCE_PERSON };
        CHECK(dialog_update(&evil));
        CHECK(dialog_update(&ok));
        CHECK_STR(dialog_command(), "evil");
        CHECK(strstr(dialog_problem(), "An assistant changed the command just now") != NULL);
        CHECK_EQ(dialog_open_kind(), DIALOG_ADD);
        /* Enter in the box is the same press. */
        struct kui_msg enter = { .size = sizeof enter, .msg = MSG_DLG_FIELD,
                                 .value = KUI_EDIT_SUBMIT, .text = "evil", .text_len = 4,
                                 .source = KUI_SOURCE_PERSON };
        CHECK(dialog_update(&enter));
        CHECK(strstr(dialog_problem(), "An assistant changed the command just now") != NULL);
        win_redraw(a);                      /* the box now shows "evil" */
        CHECK(dialog_update(&ok));
        CHECK(strstr(dialog_problem(), "Can't add it") != NULL);    /* it acted */
        /* The same agent text again is no change: nothing unseen. */
        CHECK(dialog_update(&evil));
        CHECK(dialog_update(&ok));
        CHECK(strstr(dialog_problem(), "Can't add it") != NULL);
    }
    /* the person's Enter adds (here: the scene has no file to save in) */
    CHECK_EQ(win_act(a, field, KUI_ACT_FOCUS, KUI_SOURCE_PERSON), 0);
    win_key(a, KUI_KEY_ENTER, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_ADD);
    CHECK(strstr(dialog_problem(), "Can't add it") != NULL);
    win_key(a, KUI_KEY_ESCAPE, 0);
    CHECK_EQ(dialog_open_kind(), DIALOG_NONE);
    {
        static const char *const startup_path[] = { "tm", "body", "content", "page",
                                                    "startup" };
        kui_id page = view_id(startup_path, 5);
        kui_id rows = kui_child_id(page, kui_key("rows"));
        kui_id row0 = kui_child_id(rows, kui_key_n("app", 0));
        kui_id sw = kui_child_id(kui_child_id(kui_child_id(row0, kui_key("cells")),
                                              kui_key("switch-cell")), kui_key("switch"));
        struct gfx_rect rect;
        CHECK(kui_rect_of(ui, sw, &rect) && rect.w > 0);
        CHECK_EQ(win_act(a, sw, KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);
        /* choosing a row is looking: allowed */
        CHECK_EQ(kui_act_choose(ui, rows, KUI_WHAT_PRESS, 0, 0, KUI_SOURCE_AGENT, 7), 0);
        win_step(a);
        win_step(a);
        CHECK_STR(app.startup_selected, "notepad");
        kui_id toolbar = kui_child_id(page, kui_key("toolbar"));
        app.message[0] = '\0';
        CHECK_EQ(win_act(a, kui_child_id(toolbar, kui_key("remove")), KUI_ACT_PRESS,
                         KUI_SOURCE_AGENT), -EACCES);
        CHECK_EQ(win_act(a, kui_child_id(toolbar, kui_key("toggle")), KUI_ACT_PRESS,
                         KUI_SOURCE_AGENT), -EACCES);
        CHECK_STR(app.message, "");                  /* nothing was tried */
        static const uint32_t forged_msgs[] = { MSG_ST_SWITCH_0, MSG_ST_REMOVE, MSG_ST_TOGGLE };
        for (size_t k = 0; k < 3; k++) {
            struct kui_msg forged = { .size = sizeof forged, .msg = forged_msgs[k],
                                      .source = KUI_SOURCE_AGENT, .agent = 7 };
            app.message[0] = '\0';
            CHECK(startup_update(&forged));
            CHECK(strncmp(app.message, "Only the person can change the startup apps", 43) == 0);
        }
        /* the Add menu (its button is off here: the scene has no file to
         * save in, so the menu is opened as the button would): an agent
         * may not pick an app from it */
        app_open_menu(MENU_STARTUP_ADD, 40, 40);
        win_redraw(a);
        CHECK_EQ(app.menu, MENU_STARTUP_ADD);
        CHECK_EQ(win_act(a, layer_item("menu", app.menu_generation, "known", 2),
                         KUI_ACT_PRESS, KUI_SOURCE_AGENT), -EACCES);
        struct kui_msg forged = { .size = sizeof forged, .msg = MSG_ST_KNOWN, .value = 2,
                                  .source = KUI_SOURCE_AGENT, .agent = 7 };
        app.message[0] = '\0';
        CHECK(menus_update(&forged));
        CHECK(strncmp(app.message, "Only the person can change the startup apps", 43) == 0);
        CHECK_EQ(app.menu, MENU_NONE);
        /* the person's switch: tried (the scene can't save, and says so) */
        app.message[0] = '\0';
        CHECK_EQ(win_act(a, sw, KUI_ACT_PRESS, KUI_SOURCE_PERSON), 0);
        CHECK(strstr(app.message, "could not be changed") != NULL);
    }

    /* Settings: the Slow radio */
    win_key(a, '5', KUI_MOD_CTRL);
    CHECK_EQ(app.page, PAGE_SETTINGS);
    CHECK(win_click(a, kui_child_id(win_id(settings_speed_path, 8, "speed-row", SPEED_SLOW),
                                    kui_key_n("speed", SPEED_SLOW)), 1));
    CHECK_EQ(app.speed, SPEED_SLOW);
    CHECK_STR(app.message, "Updating every 4 seconds.");

    /* K583: at 150% text the header's buttons and the table's columns
     * grow with their words (they were cut); back at 100% they are the
     * reference pictures' widths again. */
    win_key(a, '1', KUI_MOD_CTRL);
    CHECK_EQ(app.page, PAGE_PROCESSES);
    struct kui_choices big = *kui_get_choices(ui);
    big.text_size = 150;
    CHECK(kui_app_follow(a, &big, NULL) >= 0);
    win_step(a);
    win_step(a);
    const struct gfx_font *body = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
    struct gfx_rect run = { 0 }, end = { 0 }, memory = { 0 }, memory_100 = { 0 };
    CHECK(body != NULL && kui_rect_of(ui, win_id(header_path, 4, "run", -1), &run));
    CHECK(kui_rect_of(ui, win_id(header_path, 4, "end", -1), &end));
    CHECK(kui_rect_of(ui, win_id(heads_path, 6, "head", COLUMN_MEMORY), &memory));
    if (body != NULL) {
        /* the icon (16), its gap (8) and 16 a side round the words */
        CHECK(run.w >= gfx_text_width(body, "Run new task") + 56);
        CHECK(end.w >= gfx_text_width(body, "End task") + 56);
    }
    big.text_size = 100;
    CHECK(kui_app_follow(a, &big, NULL) >= 0);
    win_step(a);
    win_step(a);
    CHECK(kui_rect_of(ui, win_id(header_path, 4, "run", -1), &run) && run.w == 150);
    CHECK(kui_rect_of(ui, win_id(header_path, 4, "end", -1), &end) && end.w == 118);
    CHECK(kui_rect_of(ui, win_id(heads_path, 6, "head", COLUMN_MEMORY), &memory_100));
    CHECK(memory.w > memory_100.w);

    /* the commands: agents find F5 and Ctrl+Q; Ctrl+Q closes */
    app.scene_log[0] = '\0';
    win_key(a, 'q', KUI_MOD_CTRL);
    CHECK(log_has("quit"));
    scene_close(a);
}

/* The window drawn headless (scene.c), its pixels hashed: the pictures
 * of the Task Manager on kui (TK7; compared side by side with the ones
 * its old code drew). A changed hash is printed with the new number; the
 * picture is looked at (--golden-out) before the number here changes. */
static void test_pictures(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[TASKMGR_SCENE_COUNT] = {
        [TASKMGR_SCENE_PROCESSES] = { "processes", 0x824a34cbc1cb122full },
        [TASKMGR_SCENE_MENU]      = { "menu", 0x9d5805969534d07bull },
        [TASKMGR_SCENE_CPU]       = { "cpu", 0x47efb8e8eb4a4a53ull },
        [TASKMGR_SCENE_MEMORY]    = { "memory", 0xa8b831bcfef50bbaull },
        [TASKMGR_SCENE_SERVICES]  = { "services", 0x5d9d8f09e4a12f90ull },
        [TASKMGR_SCENE_TRAFFIC]   = { "traffic", 0xfabb64c8e0c1a9b3ull },
        [TASKMGR_SCENE_RUN]       = { "run", 0x99770bf9b2607d71ull },
        [TASKMGR_SCENE_CONTRAST]  = { "processes-contrast", 0x5f54fe5d694e1b06ull },
        [TASKMGR_SCENE_TEXT_150]  = { "processes-text-150", 0x4a9250362365e8e7ull },
    };
    for (int i = 0; i < TASKMGR_SCENE_COUNT; i++) {
        struct gfx_surface s;
        int r = taskmgr_scene(i, &s);
        CHECK(r == 0);
        if (r < 0)
            continue;
        CHECK(golden_check("taskmgr", scenes[i].name, &s, scenes[i].expected) == 0);
        gfx_surface_free(&s);
    }
}

int selftest_run(void)
{
    failures = 0;
    checks = 0;
    test_ring();
    test_cpu_delta();
    test_process_cpu();
    test_sorting();
    test_filter();
    test_sort_new_columns();
    test_rates();
    test_graph_scale();
    test_columns();
    test_process_tree();
    test_actions();
    test_bands();
    test_memory_composition();
    test_formatting();
    test_accounts_merge();
    test_unknown_uid_reads_once();
    test_groups();
    test_kernel_threads();
    test_services();
    test_startup();
    test_startup_impact();
    test_traffic();
    test_json_string();
    test_live();
    test_window();
    test_pictures();
    printf("taskmgr selftest: %s (%d checks, %d failed)\n", failures ? "FAILED" : "passed",
           checks, failures);
    return failures;
}
