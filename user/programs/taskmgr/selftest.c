/*
 * selftest.c - `taskmgr --selftest`: checks the arithmetic in model.c with
 * deterministic, made-up samples, without a window.
 *
 * Every case here is one a real machine produces only rarely - a counter
 * wrapping around after years, a processor whose timer stalled, two
 * programs with exactly the same CPU use - so it would otherwise go
 * untested until it showed nonsense on someone's screen. The exit code is
 * the number of failed checks (0 = all passed), and the kernel test suite
 * (src/proc/taskman_test.c) runs this.
 */
#include "taskmgr.h"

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

    /* Values are clamped to 100%. */
    ring_push(&r, 5000);
    CHECK_EQ(ring_latest(&r), PERMILLE_MAX);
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
}

/* ---------------------------------------------------------- formatting -- */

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
    test_formatting();
    printf("taskmgr selftest: %s (%d checks, %d failed)\n", failures ? "FAILED" : "passed",
           checks, failures);
    return failures;
}
