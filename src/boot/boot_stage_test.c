/*
 * boot_stage_test.c - the boot stages (boot_stage.h): the table, the
 * arithmetic, the test options, the contained workers (side by side, a
 * hung one holding up no other, one finishing late, deadlines from the
 * stage's start), the problem lines and lateness (K448), this boot's own
 * stages and workers, and the boot report's record (HWINFO_BOOT_STAGES).
 */
#include "test/ktest.h"
#include "boot/boot_stage.h"
#include "abi/hwinfo.h"
#include "proc/syscall_hwinfo.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "mm/memory.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "sched/thread.h"

/* A failed check with its own message. */
#define KCHECK_SAYS(condition, ...)                                          \
    do {                                                                     \
        if (!(condition)) {                                                  \
            ktest_fail(ktest_ctx, __FILE__, __LINE__, __VA_ARGS__);          \
            return;                                                          \
        }                                                                    \
    } while (0)

KTEST(boot_stages_have_a_name_a_class_and_a_deadline)
{
    for (unsigned s = 0; s < BOOT_STAGES; s++) {
        const struct boot_stage_info *i = boot_stage_info((enum boot_stage)s);
        KCHECK(i != NULL && i->name != NULL && i->option != NULL);
        if (i == NULL || i->name == NULL || i->option == NULL)
            continue;
        KCHECK(i->deadline_ms >= 1000);
        KCHECK(i->class >= BOOT_STAGE_FATAL && i->class <= BOOT_STAGE_OPTIONAL);
        for (const char *c = i->option; *c; c++)                /* one word */
            KCHECK((*c >= 'a' && *c <= 'z'));
        for (unsigned t = 0; t < s; t++)
            KCHECK(strcmp(boot_stage_info((enum boot_stage)t)->option, i->option) != 0);
    }
    KCHECK(boot_stage_info(BOOT_STAGES) == NULL);
    /* The classes the plan gives them. */
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_MEMORY)->class, BOOT_STAGE_FATAL);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_SCHEDULER)->class, BOOT_STAGE_FATAL);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_BOOT_FILES)->class, BOOT_STAGE_RECOVERABLE);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_FILE_SYSTEMS)->class, BOOT_STAGE_RECOVERABLE);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_PROCESSORS)->class, BOOT_STAGE_OPTIONAL);
    KCHECK_EQ(boot_stage_info(BOOT_STAGE_NETWORK)->class, BOOT_STAGE_OPTIONAL);
    KCHECK(strcmp(boot_stage_class_name(BOOT_STAGE_RECOVERABLE), "recoverable") == 0);
}

KTEST(boot_stage_times_and_deadlines_are_computed_exactly)
{
    KCHECK_EQ(boot_stage_tsc_to_ms(1000, 1000 + 3000000, 1000000000), 3u);
    KCHECK_EQ(boot_stage_tsc_to_ms(0, 2999999, 1000000000), 2u);       /* rounds down */
    KCHECK_EQ(boot_stage_tsc_to_ms(5, 4, 1000000000), 0u);             /* before: 0 */
    KCHECK_EQ(boot_stage_tsc_to_ms(0, 12345, 0), 0u);                  /* no rate */
    /* A counter near the top: no overflow in the arithmetic. */
    uint64_t hz = 3000000000ull, big = 0xFFFFFFFFFFFFFFF0ull;
    KCHECK_EQ(boot_stage_tsc_to_ms(0, big, hz), big / hz * 1000 + big % hz * 1000 / hz);

    uint32_t d = boot_stage_info(BOOT_STAGE_NETWORK)->deadline_ms;
    KCHECK(!boot_stage_overdue(BOOT_STAGE_NETWORK, 100, 100 + d));      /* at it: not yet */
    KCHECK(boot_stage_overdue(BOOT_STAGE_NETWORK, 100, 100 + d + 1));
    KCHECK(!boot_stage_overdue(BOOT_STAGE_NETWORK, 500, 100));          /* clock behind */
    KCHECK(!boot_stage_overdue(BOOT_STAGES, 0, ~0ull));

    /* Hung: past the deadline AND the grace, not before. */
    uint64_t hung_at = 100 + d + BOOT_STAGE_HANG_GRACE_MS;
    KCHECK(!boot_stage_hung(BOOT_STAGE_NETWORK, 100, 100 + d + 1));   /* only late */
    KCHECK(!boot_stage_hung(BOOT_STAGE_NETWORK, 100, hung_at));
    KCHECK(boot_stage_hung(BOOT_STAGE_NETWORK, 100, hung_at + 1));
    KCHECK(!boot_stage_hung(BOOT_STAGE_NETWORK, 500, 100));
    KCHECK(!boot_stage_hung(BOOT_STAGES, 0, ~0ull));
}

KTEST(boot_stages_storage_and_network_are_contained_and_only_they)
{
    for (unsigned s = 0; s < BOOT_STAGES; s++) {
        const struct boot_stage_info *i = boot_stage_info((enum boot_stage)s);
        bool want = s == BOOT_STAGE_STORAGE || s == BOOT_STAGE_NETWORK;
        KCHECK_SAYS(i->contained == want, "stage %s: contained is %d", i->name, i->contained);
        /* Only an optional stage may be left behind by the boot. */
        KCHECK(!i->contained || i->class == BOOT_STAGE_OPTIONAL);
    }
}

/* ---- the contained worker ---- */

static void quick_work(void *argument)
{
    __atomic_store_n((int *)argument, 1, __ATOMIC_RELEASE);
}

static void slow_work(void *argument)
{
    thread_sleep_ms(300);
    __atomic_store_n((int *)argument, 1, __ATOMIC_RELEASE);
}

KTEST(boot_stage_contained_work_is_waited_for_until_its_deadline_only)
{
    /* Static: a worker not waited for keeps using its run. */
    static struct boot_stage_contained run;
    static int done;

    /* Quick work: waited for, finished. */
    memset(&run, 0, sizeof run);
    done = 0;
    run.work = quick_work;
    run.argument = &done;
    KCHECK(boot_stage_contain(&run, "ktest: quick", 2000));
    KCHECK_EQ(__atomic_load_n(&done, __ATOMIC_ACQUIRE), 1);

    /* Slow work: given up at the deadline, while it still runs... */
    memset(&run, 0, sizeof run);
    done = 0;
    run.work = slow_work;
    run.argument = &done;
    KCHECK(!boot_stage_contain(&run, "ktest: slow", 50));
    KCHECK_EQ(__atomic_load_n(&done, __ATOMIC_ACQUIRE), 0);
    /* ...and it finishes on its own later, and says so. */
    KCHECK_EQ(semaphore_down_timeout(&run.done, 5000), 0);
    KCHECK_EQ(__atomic_load_n(&done, __ATOMIC_ACQUIRE), 1);

    /* A stall (bootstage.stall) is applied in the worker, not here. */
    memset(&run, 0, sizeof run);
    done = 0;
    run.work = quick_work;
    run.argument = &done;
    run.stall_ms = 300;
    KCHECK(!boot_stage_contain(&run, "ktest: stalled", 50));
    KCHECK_EQ(semaphore_down_timeout(&run.done, 5000), 0);
    KCHECK_EQ(__atomic_load_n(&done, __ATOMIC_ACQUIRE), 1);
}

/* Two works of 300 ms each, side by side: both in time, in about 300 ms
 * - not 600, as one after the other would take. */
KTEST(boot_stage_workers_run_side_by_side)
{
    static struct boot_stage_contained runs[2];
    static int done[2];
    memset(runs, 0, sizeof runs);
    for (int i = 0; i < 2; i++) {
        done[i] = 0;
        runs[i].work = slow_work;           /* 300 ms */
        runs[i].argument = &done[i];
        runs[i].deadline_ms = 5000;
        strlcpy(runs[i].record.name, i == 0 ? "ktest: one" : "ktest: two",
                sizeof runs[i].record.name);
        runs[i].record.stage = BOOT_STAGES;
    }
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(boot_stage_contain_all(runs, 2), 2u);
    uint64_t took = timer_uptime_ms() - start;
    /* Generous for a loaded host, still well below one after the other. */
    KCHECK_SAYS(took < 550, "two 300 ms works took %lu ms: not side by side", took);
    for (int i = 0; i < 2; i++) {
        struct boot_stage_worker_record r;
        boot_stage_contained_record(&runs[i], &r);
        KCHECK(r.finished && !r.abandoned && r.start_tsc != 0 && r.end_tsc != 0);
        KCHECK_EQ(boot_stage_worker_outcome(&r), BOOT_WORKER_IN_TIME);
        KCHECK_EQ(__atomic_load_n(&done[i], __ATOMIC_ACQUIRE), 1);
    }
}

/* Long beside the 150 ms deadline below: the test asks only that the wait
 * ended well before this work did, so a loaded host that wakes the test
 * hundreds of milliseconds late still passes (K882: a 500 ms bound on the
 * wait failed past 450 ms of host delay, the code being right). */
#define HANG_WORK_MS 2500

static void hang_work(void *argument)
{
    thread_sleep_ms(HANG_WORK_MS);          /* a controller that won't answer */
    __atomic_store_n((int *)argument, 1, __ATOMIC_RELEASE);
}

/* The fault the boot is built for: a disk controller's start that hangs
 * ("ahci") and one that works ("nvme"). The working one finishes within
 * its own deadline and its result is there; the boot stops waiting for
 * the hung one at ITS deadline; later the hung one finishes and is
 * recorded as finished late. */
KTEST(boot_stage_hung_worker_holds_up_no_other)
{
    static struct boot_stage_contained runs[2];
    static int done[2];
    memset(runs, 0, sizeof runs);
    done[0] = done[1] = 0;
    runs[0].work = hang_work;
    runs[0].argument = &done[0];
    runs[0].deadline_ms = 150;
    strlcpy(runs[0].record.name, "ktest: ahci", sizeof runs[0].record.name);
    runs[0].record.stage = BOOT_STAGES;
    runs[1].work = quick_work;
    runs[1].argument = &done[1];
    runs[1].deadline_ms = 3000;
    strlcpy(runs[1].record.name, "ktest: nvme", sizeof runs[1].record.name);
    runs[1].record.stage = BOOT_STAGES;

    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(boot_stage_contain_all(runs, 2), 1u);
    uint64_t took = timer_uptime_ms() - start;
    /* The boot stopped waiting at the hung one's deadline, not at its end
     * (HANG_WORK_MS); its unfinished state below says the same. */
    KCHECK_SAYS(took >= 150 && took < HANG_WORK_MS - 300,
                "waited %lu ms for a 150 ms deadline", took);
    struct boot_stage_worker_record hung, ok;
    boot_stage_contained_record(&runs[0], &hung);
    boot_stage_contained_record(&runs[1], &ok);
    KCHECK_EQ(boot_stage_worker_outcome(&ok), BOOT_WORKER_IN_TIME);
    KCHECK_EQ(__atomic_load_n(&done[1], __ATOMIC_ACQUIRE), 1);     /* its result: kept */
    KCHECK_EQ(boot_stage_worker_outcome(&hung), BOOT_WORKER_ABANDONED);
    KCHECK(hung.end_tsc == 0 && hung.deadline_ms == 150);
    KCHECK_EQ(__atomic_load_n(&done[0], __ATOMIC_ACQUIRE), 0);

    /* It finishes on its own: finished late, its end time recorded. */
    KCHECK_EQ(semaphore_down_timeout(&runs[0].done, HANG_WORK_MS + 5000), 0);
    boot_stage_contained_record(&runs[0], &hung);
    KCHECK_EQ(boot_stage_worker_outcome(&hung), BOOT_WORKER_FINISHED_LATE);
    KCHECK(hung.finished && hung.abandoned && hung.end_tsc > hung.start_tsc);
    KCHECK_EQ(__atomic_load_n(&done[0], __ATOMIC_ACQUIRE), 1);
}

/* A worker whose thread can't be made (RAM out) is not run in the boot
 * thread any more, where its deadline couldn't hold and a hung controller
 * stopped the boot before rescue was possible (outside review of
 * kernel.c, 1 January 2027): it is left out - never run, abandoned, not
 * waited for - and the other worker still runs and is waited for. */
KTEST(boot_stage_worker_without_a_thread_is_left_out_not_run_unbounded)
{
    static struct boot_stage_contained runs[2];
    static int done[2];
    memset(runs, 0, sizeof runs);
    done[0] = done[1] = 0;
    runs[0].work = hang_work;           /* would hold the boot HANG_WORK_MS */
    runs[0].argument = &done[0];
    runs[0].deadline_ms = 150;
    strlcpy(runs[0].record.name, "ktest: nothread", sizeof runs[0].record.name);
    runs[0].record.stage = BOOT_STAGES;
    runs[1].work = quick_work;
    runs[1].argument = &done[1];
    runs[1].deadline_ms = 3000;
    strlcpy(runs[1].record.name, "ktest: other", sizeof runs[1].record.name);
    runs[1].record.stage = BOOT_STAGES;

    boot_stage_test_refuse_threads(1);  /* the first worker's thread fails */
    uint64_t start = timer_uptime_ms();
    KCHECK_EQ(boot_stage_contain_all(runs, 2), 1u);
    uint64_t took = timer_uptime_ms() - start;
    boot_stage_test_refuse_threads(0);
    /* Not its work's length (HANG_WORK_MS), nor even its deadline: it is
     * not waited for; the other is quick. */
    KCHECK_SAYS(took < HANG_WORK_MS - 300, "the boot waited %lu ms", took);
    struct boot_stage_worker_record left, ok;
    boot_stage_contained_record(&runs[0], &left);
    boot_stage_contained_record(&runs[1], &ok);
    KCHECK_EQ(boot_stage_worker_outcome(&ok), BOOT_WORKER_IN_TIME);
    KCHECK_EQ(__atomic_load_n(&done[1], __ATOMIC_ACQUIRE), 1);
    KCHECK_EQ(boot_stage_worker_outcome(&left), BOOT_WORKER_ABANDONED);
    KCHECK(!left.finished && left.end_tsc == 0);
    KCHECK_EQ(__atomic_load_n(&done[0], __ATOMIC_ACQUIRE), 0);     /* never ran */
    /* And never will: nothing was started to run it. */
    KCHECK_EQ(semaphore_down_timeout(&runs[0].done, 300), -ETIMEDOUT);
    KCHECK_EQ(__atomic_load_n(&done[0], __ATOMIC_ACQUIRE), 0);
}

/* K448: a stage's workers are waited for until their deadlines from the
 * STAGE's start, not from when the waits begin - so the waits end by the
 * stage's deadline. A start whose deadline is already past waits not at
 * all; one still inside it waits for the work as usual. */
KTEST(boot_stage_workers_deadlines_count_from_the_stages_start)
{
    static struct boot_stage_contained run;
    static int done;
    memset(&run, 0, sizeof run);
    done = 0;
    run.work = slow_work;                   /* 300 ms */
    run.argument = &done;
    run.deadline_ms = 400;
    strlcpy(run.record.name, "ktest: past", sizeof run.record.name);
    run.record.stage = BOOT_STAGES;
    uint64_t now = timer_uptime_ms();
    KCHECK(now > 500);                      /* the tests run after the boot */
    if (now <= 500)
        return;
    uint64_t start = timer_uptime_ms();
    /* The "stage" began 500 ms ago: its 400 ms are gone. Counted from now,
     * the 300 ms work would be waited for and be in time. */
    KCHECK_EQ(boot_stage_contain_from(&run, 1, now - 500), 0u);
    uint64_t took = timer_uptime_ms() - start;
    KCHECK_SAYS(took < 250, "waited %lu ms past a deadline already over", took);
    KCHECK_EQ(semaphore_down_timeout(&run.done, 5000), 0);     /* let it finish */

    memset(&run, 0, sizeof run);
    done = 0;
    run.work = quick_work;
    run.argument = &done;
    run.deadline_ms = 2000;
    strlcpy(run.record.name, "ktest: inside", sizeof run.record.name);
    run.record.stage = BOOT_STAGES;
    KCHECK_EQ(boot_stage_contain_from(&run, 1, timer_uptime_ms() - 100), 1u);
    KCHECK_EQ(__atomic_load_n(&done, __ATOMIC_ACQUIRE), 1);
}

/* K448: a contained stage whose waits were cut at its deadline stopped
 * there; the few ms the cut itself takes are not an overrun. Only its own
 * work before the waits can make it late - and any other stage's time. */
KTEST(boot_stage_cut_at_its_deadline_is_not_over_it)
{
    uint32_t d = boot_stage_info(BOOT_STAGE_NETWORK)->deadline_ms;
    /* The case K448 saw: the waits ended at the deadline, logged ~10 ms on. */
    KCHECK(!boot_stage_ended_late(BOOT_STAGE_NETWORK, d + 10, true, 5));
    KCHECK(!boot_stage_ended_late(BOOT_STAGE_NETWORK, d + 10, true, d));
    KCHECK(boot_stage_ended_late(BOOT_STAGE_NETWORK, d + 10, true, d + 1));  /* own work */
    /* Not cut: the whole time counts, as for every stage. */
    KCHECK(!boot_stage_ended_late(BOOT_STAGE_NETWORK, d, false, 0));
    KCHECK(boot_stage_ended_late(BOOT_STAGE_NETWORK, d + 1, false, 0));
    uint32_t dd = boot_stage_info(BOOT_STAGE_DEVICES)->deadline_ms;
    KCHECK(boot_stage_ended_late(BOOT_STAGE_DEVICES, dd + 1, false, dd + 1));
    KCHECK(!boot_stage_ended_late(BOOT_STAGES, ~0ull, false, ~0ull));
}

/* How many times `needle` occurs in `text`. */
static unsigned occurrences(const char *text, const char *needle)
{
    unsigned n = 0;
    for (const char *at = strstr(text, needle); at != NULL; at = strstr(at + 1, needle))
        n++;
    return n;
}

/* K448: the warning for workers left behind says that the boot goes on
 * once, in one sentence - not "...; the boot goes on without it. The boot
 * goes on (an optional stage)". */
KTEST(boot_stage_left_behind_warning_says_it_once)
{
    char problem[96], line[256];
    boot_stage_left_behind_problem(10000, "net0 00:03.0", problem, sizeof problem);
    KCHECK(strcmp(problem, "did not finish within its deadline of 10000 ms (net0 00:03.0)") == 0);
    size_t n = boot_stage_problem_line(BOOT_STAGE_NETWORK, problem, line, sizeof line);
    KCHECK(n > 0 && n < sizeof line);
    KCHECK_SAYS(strcmp(line, "Boot stage: network had a problem - did not finish within its "
                             "deadline of 10000 ms (net0 00:03.0). The boot goes on (an "
                             "optional stage)") == 0, "said: %s", line);
    KCHECK_SAYS(occurrences(line, "goes on") == 1, "said: %s", line);
    KCHECK_EQ(occurrences(line, ". "), 1u);                 /* one full stop: ". The boot" */

    /* Each class says its own answer once, whatever the problem. */
    boot_stage_problem_line(BOOT_STAGE_FILE_SYSTEMS, "no root", line, sizeof line);
    KCHECK(strcmp(line, "Boot stage: file systems FAILED - no root. No services start: the "
                        "rescue console opens instead") == 0);
    boot_stage_problem_line(BOOT_STAGE_MEMORY, "no map", line, sizeof line);
    KCHECK(strcmp(line, "boot stage 'memory' failed: no map") == 0);
    /* No stage, no room, a small buffer: never past it. */
    line[0] = 'x';
    KCHECK_EQ(boot_stage_problem_line(BOOT_STAGES, "x", line, sizeof line), 0u);
    KCHECK_EQ(line[0], '\0');
    char tiny[8];
    boot_stage_problem_line(BOOT_STAGE_NETWORK, problem, tiny, sizeof tiny);
    KCHECK(memchr(tiny, '\0', sizeof tiny) != NULL);
    boot_stage_left_behind_problem(1, "a", tiny, 0);        /* no room: nothing */
}

/* A stage's outcome from its record: the strongest fact wins. */
KTEST(boot_stage_outcomes_follow_the_record)
{
    struct boot_stage_record r;
    memset(&r, 0, sizeof r);
    uint32_t d = boot_stage_info(BOOT_STAGE_STORAGE)->deadline_ms;
    KCHECK_EQ(boot_stage_outcome_of(BOOT_STAGE_STORAGE, &r, 0, true), BOOT_STAGE_NOT_RUN);
    r.start_tsc = 100;
    KCHECK_EQ(boot_stage_outcome_of(BOOT_STAGE_STORAGE, &r, 0, true), BOOT_STAGE_RUNNING);
    r.end_tsc = 200;
    KCHECK_EQ(boot_stage_outcome_of(BOOT_STAGE_STORAGE, &r, d, true), BOOT_STAGE_IN_TIME);
    KCHECK_EQ(boot_stage_outcome_of(BOOT_STAGE_STORAGE, &r, d + 1, true), BOOT_STAGE_OVERRAN);
    r.abandoned = true;
    KCHECK_EQ(boot_stage_outcome_of(BOOT_STAGE_STORAGE, &r, d, false), BOOT_STAGE_ABANDONED);
    KCHECK_EQ(boot_stage_outcome_of(BOOT_STAGE_STORAGE, &r, d, true),
              BOOT_STAGE_FINISHED_LATE);
    r.recovered = true;
    KCHECK_EQ(boot_stage_outcome_of(BOOT_STAGE_STORAGE, &r, d, true), BOOT_STAGE_RECOVERY);
    KCHECK_EQ(boot_stage_outcome_of(BOOT_STAGES, &r, 0, true), BOOT_STAGE_NOT_RUN);
    struct boot_stage_worker_record w;
    memset(&w, 0, sizeof w);
    KCHECK_EQ(boot_stage_worker_outcome(&w), BOOT_WORKER_RUNNING);
    w.finished = true;
    KCHECK_EQ(boot_stage_worker_outcome(&w), BOOT_WORKER_IN_TIME);
    w.finished = false;
    w.abandoned = true;
    KCHECK_EQ(boot_stage_worker_outcome(&w), BOOT_WORKER_ABANDONED);
    w.finished = true;
    KCHECK_EQ(boot_stage_worker_outcome(&w), BOOT_WORKER_FINISHED_LATE);
}

/* The record programs read (HWINFO_BOOT_STAGES): its layout, and this
 * boot as it went - every stage in order, in time, with its deadline;
 * the disk controllers' and the network adapters' workers under their
 * stages. */
KTEST(boot_stage_report_record_has_every_stage_and_worker)
{
    KCHECK_EQ(sizeof(struct hwinfo_boot_stages), 3112u);
    KCHECK_EQ(__builtin_offsetof(struct hwinfo_boot_stages, stages), 40u);
    KCHECK_EQ(__builtin_offsetof(struct hwinfo_boot_stages, workers), 40u + 144u * 16u);
    KCHECK_EQ(__builtin_offsetof(struct hwinfo_boot_stage, problem), 48u);
    KCHECK_EQ(__builtin_offsetof(struct hwinfo_boot_worker, start_ms), 32u);

    struct hwinfo_boot_stages *b = kmalloc(sizeof *b);
    KCHECK(b != NULL);
    KCHECK_EQ(hwinfo_fill(HWINFO_BOOT_STAGES, 0, true, b), 0);
    KCHECK_EQ(b->h.size, (uint32_t)sizeof *b);
    KCHECK_EQ(b->h.version, 1u);
    KCHECK_EQ(b->stage_count, (uint32_t)BOOT_STAGES);
    KCHECK(b->timed == 1 && b->total_ms > 0);
    uint64_t last_end = 0;
    bool ok = true;
    for (unsigned s = 0; s < BOOT_STAGES && ok; s++) {
        const struct hwinfo_boot_stage *st = &b->stages[s];
        const struct boot_stage_info *i = boot_stage_info((enum boot_stage)s);
        ok = strcmp(st->name, i->name) == 0 && st->deadline_ms == i->deadline_ms &&
             st->class == (uint32_t)i->class &&
             ((st->flags & HWINFO_BOOT_STAGE_CONTAINED) != 0) == i->contained &&
             st->end_ms >= st->start_ms && st->end_ms <= b->total_ms &&
             (st->outcome == HWINFO_BOOT_OUTCOME_IN_TIME);
        /* (Ends compared loosely: the counters of two CPUs agree only to
         * within their sync, and the boot thread moves between them.) */
        if (st->end_ms > last_end)
            last_end = st->end_ms;
        KCHECK_SAYS(ok, "stage %s: '%s' %lu..%lu ms, deadline %u, outcome %u, flags %#x",
                    i->name, st->name, st->start_ms, st->end_ms, st->deadline_ms, st->outcome,
                    st->flags);
    }
    KCHECK_EQ(last_end, b->total_ms);
    /* The test machine has an AHCI controller, an NVMe disk and an
     * e1000: workers "ahci", "nvme" and "net0 ...", all in time. */
    KCHECK_EQ(b->worker_count, (uint32_t)boot_stage_worker_count());
    bool ahci = false, nvme = false, net = false;
    for (uint32_t w = 0; w < b->worker_count; w++) {
        const struct hwinfo_boot_worker *wk = &b->workers[w];
        const struct hwinfo_boot_stage *st = &b->stages[wk->stage];
        KCHECK_SAYS(wk->outcome == HWINFO_BOOT_OUTCOME_IN_TIME,
                    "worker %s: outcome %u", wk->name, wk->outcome);
        /* (1 ms of slack: the worker may run on a CPU whose counter is
         * a little behind the boot thread's.) */
        KCHECK_SAYS(wk->start_ms + 1 >= st->start_ms && wk->end_ms + 1 >= wk->start_ms &&
                    wk->deadline_ms <= st->deadline_ms && wk->reserved == 0,
                    "worker %s: %lu..%lu in stage %lu..%lu", wk->name, wk->start_ms,
                    wk->end_ms, st->start_ms, st->end_ms);
        ahci |= wk->stage == BOOT_STAGE_STORAGE && strcmp(wk->name, "ahci") == 0;
        nvme |= wk->stage == BOOT_STAGE_STORAGE && strcmp(wk->name, "nvme") == 0;
        net |= wk->stage == BOOT_STAGE_NETWORK && strncmp(wk->name, "net0 ", 5) == 0;
    }
    KCHECK_SAYS(ahci && nvme && net, "workers: ahci %d, nvme %d, net0 %d", ahci, nvme, net);
    /* Not root: the same, the problems blanked (this boot may have one:
     * a processor that did not come up on a slow host). */
    KCHECK_EQ(hwinfo_fill(HWINFO_BOOT_STAGES, 0, false, b), 0);
    for (unsigned s = 0; s < BOOT_STAGES; s++)
        KCHECK_EQ(b->stages[s].problem[0], '\0');
    kfree(b);
}

KTEST(boot_stage_test_options_name_one_stage)
{
    KCHECK_EQ(boot_stage_from_option("quiet bootstage.fail=network", "fail"),
              BOOT_STAGE_NETWORK);
    KCHECK_EQ(boot_stage_from_option("bootstage.stall=filesystems nopause", "stall"),
              BOOT_STAGE_FILE_SYSTEMS);
    KCHECK_EQ(boot_stage_from_option("bootstage.fail=network", "stall"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("bootstage.fail=net", "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("bootstage.fail=networks", "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("", "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option(NULL, "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("bootstage.fail=early", "fail"), BOOT_STAGES);
    KCHECK_EQ(boot_stage_from_option("bootstage.stall=memory", "stall"), BOOT_STAGE_MEMORY);
}

KTEST(boot_stages_of_this_boot_ran_in_order_and_on_time)
{
    /* (Not compared across stages by counter: the boot thread moves
     * between CPUs, whose counters agree only to within their sync.) */
    for (unsigned s = 0; s < BOOT_STAGES; s++) {
        struct boot_stage_record r;
        boot_stage_record_get((enum boot_stage)s, &r);
        const struct boot_stage_info *i = boot_stage_info((enum boot_stage)s);
        KCHECK_SAYS(r.start_tsc != 0 && r.end_tsc != 0, "stage %s did not run", i->name);
        /* An optional stage may have a problem on a slow host (a
         * processor that did not come online in time): not a failure. */
        KCHECK_SAYS(!r.failed || i->class == BOOT_STAGE_OPTIONAL, "stage %s failed: %s",
                    i->name, r.problem);
        KCHECK_SAYS(!r.late && !r.overdue_reported, "stage %s was late", i->name);
        KCHECK_SAYS(r.logged, "stage %s was not logged", i->name);
    }
    KCHECK(boot_stage_rescue_reason() == NULL);
    /* The boot is over: no stage runs, so the watchdog has nothing to say. */
    char text[96];
    uint64_t seconds;
    KCHECK(!boot_stage_watch(~0ull / 2, NULL, text, sizeof text, &seconds));
    /* ...nor anything to act on; no stage was acted on in this boot. */
    boot_stage_watch_hang(~0ull / 2, NULL);
    KCHECK(!boot_stage_hang_acted());
    for (unsigned s = 0; s < BOOT_STAGES; s++) {
        struct boot_stage_record r;
        boot_stage_record_get((enum boot_stage)s, &r);
        KCHECK_SAYS(!r.abandoned && !r.recovered, "stage %s was left behind",
                    boot_stage_info(s)->name);
    }
    /* Every contained worker of this boot finished in time. */
    size_t workers = boot_stage_worker_count();
    KCHECK(workers >= 2 && workers <= BOOT_STAGE_WORKERS_MAX);
    for (size_t w = 0; w < workers; w++) {
        struct boot_stage_worker_record r;
        KCHECK(boot_stage_worker_get(w, &r));
        KCHECK_SAYS(boot_stage_worker_outcome(&r) == BOOT_WORKER_IN_TIME,
                    "worker %s: outcome %d", r.name, (int)boot_stage_worker_outcome(&r));
        KCHECK(r.stage == BOOT_STAGE_STORAGE || r.stage == BOOT_STAGE_NETWORK);
    }
    struct boot_stage_worker_record none;
    KCHECK(!boot_stage_worker_get(workers, &none));
}

KTEST(boot_stage_slowest_names_the_stages_that_took_longest)
{
    char text[128];
    boot_stage_slowest(3, text, sizeof text);
    KCHECK(text[0] != '\0');                    /* the boot ran: some took time */
    /* At most three, comma-separated, each "<name> <n> ms". */
    unsigned commas = 0;
    for (const char *c = text; *c; c++)
        commas += *c == ',';
    KCHECK(commas <= 2);
    KCHECK(strstr(text, " ms") != NULL);
    /* Cut short cleanly into a small buffer, never past it. */
    char tiny[8];
    memset(tiny, 'x', sizeof tiny);
    boot_stage_slowest(3, tiny, sizeof tiny);
    KCHECK(memchr(tiny, '\0', sizeof tiny) != NULL);
    boot_stage_slowest(0, text, sizeof text);
    KCHECK_EQ(text[0], '\0');
    boot_stage_slowest(3, text, 0);             /* no room: nothing written */
}

/*
 * G3c: boot_stage_run_workers asserts that no worker's argument is on the
 * calling thread's kernel stack (an abandoned worker would read it after
 * the caller returned). The predicate it uses, at its edges, and on this
 * very thread's stack: a local is on it, a static and a heap block not.
 */
KTEST(boot_stage_argument_on_a_kernel_stack_is_recognised)
{
    static uint8_t memory[512];
    uint8_t *fake_stack = memory + 128;     /* a "stack" of 256 bytes inside it */
    KCHECK(boot_stage_on_stack(fake_stack, fake_stack, 256));
    KCHECK(boot_stage_on_stack(fake_stack + 255, fake_stack, 256));
    KCHECK(!boot_stage_on_stack(fake_stack + 256, fake_stack, 256));
    KCHECK(!boot_stage_on_stack(memory + 127, fake_stack, 256));
    KCHECK(!boot_stage_on_stack(NULL, fake_stack, 256));
    KCHECK(!boot_stage_on_stack(fake_stack, NULL, 256));                    /* no stack */
    KCHECK(!boot_stage_on_stack(fake_stack, fake_stack, 0));
    /* A stack at the top of the address space: no wrap. */
    KCHECK(boot_stage_on_stack((void *)UINTPTR_MAX, (void *)(UINTPTR_MAX - 15), 16));
    KCHECK(!boot_stage_on_stack((void *)0x10, (void *)(UINTPTR_MAX - 15), 32));

    const struct thread *self = thread_current();
    KCHECK(self != NULL && self->stack != NULL);
    if (self == NULL || self->stack == NULL)
        return;
    size_t bytes = self->stack_pages * PAGE_SIZE;
    int local = 0;
    void *heap = kmalloc(16);
    KCHECK(boot_stage_on_stack(&local, self->stack, bytes));
    KCHECK(!boot_stage_on_stack(memory, self->stack, bytes));
    KCHECK(heap == NULL || !boot_stage_on_stack(heap, self->stack, bytes));
    kfree(heap);
}

/* K882: the hang answer's path, which the boot never takes in a test run.
 * A stage hung past its deadline and the grace is marked once - a second
 * round (or a second watchdog) changes nothing - with the sentence that
 * names the stage and what the boot thread waits for; the answer stops
 * with the report for a fatal stage or before the file system is up, and
 * opens the rescue console otherwise. */
KTEST(boot_stage_hang_answer_acts_once_and_chooses_by_class)
{
    struct boot_stage_record r;
    memset(&r, 0, sizeof r);
    r.start_ms = 1000;
    bool acted = false;
    uint64_t ran = 77;
    uint32_t limit = boot_stage_info(BOOT_STAGE_SECURITY)->deadline_ms + BOOT_STAGE_HANG_GRACE_MS;
    /* Not hung yet: at the limit exactly. */
    KCHECK(!boot_stage_hang_mark(BOOT_STAGE_SECURITY, &r, 1000 + limit, &acted, &ran));
    KCHECK(!acted && !r.failed && !r.recovered && ran == 0);
    /* Hung: marked, once. */
    KCHECK(boot_stage_hang_mark(BOOT_STAGE_SECURITY, &r, 1000 + limit + 2000, &acted, &ran));
    KCHECK(acted && r.failed && r.recovered);
    KCHECK_EQ(ran, (uint64_t)limit + 2000);
    char expect[32];
    ksnprintf(expect, sizeof expect, "hung: %lu s", ran / 1000);
    KCHECK_STR_EQ(r.problem, expect);
    r.failed = false;
    KCHECK(!boot_stage_hang_mark(BOOT_STAGE_SECURITY, &r, 1000 + limit + 9000, &acted, &ran));
    KCHECK(!r.failed && ran == 0);
    /* Another stage, the answer already given: nothing either. */
    struct boot_stage_record other;
    memset(&other, 0, sizeof other);
    KCHECK(!boot_stage_hang_mark(BOOT_STAGE_STORAGE, &other, ~0ull / 2, &acted, &ran));
    KCHECK(!other.failed);

    char why[160];
    boot_stage_hang_why(BOOT_STAGE_SECURITY, 20500, "a mutex (\"accounts\")", why, sizeof why);
    KCHECK_STR_EQ(why, "boot stage 'security' did not finish in 20 s (deadline 5 s); the boot "
                       "thread waits for a mutex (\"accounts\")");
    boot_stage_hang_why(BOOT_STAGE_SECURITY, 20500, NULL, why, sizeof why);
    KCHECK_STR_EQ(why, "boot stage 'security' did not finish in 20 s (deadline 5 s); the boot "
                       "thread is running");

    KCHECK_EQ(boot_stage_hang_choose(BOOT_STAGE_MEMORY, true), BOOT_HANG_STOP_FATAL);
    KCHECK_EQ(boot_stage_hang_choose(BOOT_STAGE_SCHEDULER, false), BOOT_HANG_STOP_FATAL);
    KCHECK_EQ(boot_stage_hang_choose(BOOT_STAGE_STORAGE, false), BOOT_HANG_STOP_TOO_EARLY);
    KCHECK_EQ(boot_stage_hang_choose(BOOT_STAGE_STORAGE, true), BOOT_HANG_RESCUE);
    KCHECK_EQ(boot_stage_hang_choose(BOOT_STAGE_SECURITY, true), BOOT_HANG_RESCUE);
    KCHECK_EQ(boot_stage_hang_choose(BOOT_STAGES, true), BOOT_HANG_STOP_FATAL);
}
