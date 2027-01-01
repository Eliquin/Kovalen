/*
 * boot_stage.c - the kernel's boot stages (boot_stage.h).
 *
 * Only the boot thread calls boot_stage_begin and boot_stage_fail; the
 * watchdog thread reads the running stage through boot_stage_watch, and
 * the tests and benchmarks copy records (boot_stage_record_get). The
 * small lock keeps them apart: every record field is read and written
 * under it, and nothing is logged while it is held (what a log line needs
 * is copied out first).
 *
 * The counter's rate is published once (boot_stage_clock_ready): tsc_hz
 * is written first, then clock_known with release order; a reader that
 * sees clock_known (acquire) sees tsc_hz and origin_tsc too.
 *
 * CONTAINED WORKERS (boot_stage_run_workers) write their own record when
 * their work returns, under the same lock, and the boot thread marks the
 * ones it stops waiting for under it: whichever comes first decides -
 * a worker that finished before the boot gave up counts as in time, one
 * the boot gave up on first is abandoned (and, if it ever returns,
 * finished late). Their runs are static slots, handed out by the boot
 * thread only (workers_used, published under the lock for the report).
 */
#include "boot/boot_stage.h"
#include "boot/boot_info.h"
#include "boot/boot_policy.h"
#include "arch/x86_64/tsc.h"
#include "arch/x86_64/cpu.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/memory.h"          /* PAGE_SIZE */
#include "sync/spinlock.h"
#include "sync/semaphore.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/panic.h"
#include "lib/string.h"
#include "abi/hwinfo.h"
#include <stdarg.h>

/* Deadlines: well above what any working machine takes - QEMU without
 * KVM included (a few seconds for the whole kernel) - so that only a
 * stage that is really stuck, or a device that answers far too slowly,
 * crosses one. */
static const struct boot_stage_info stages[BOOT_STAGES] = {
    [BOOT_STAGE_EARLY]        = { "early",        "early",       BOOT_STAGE_FATAL,        5000 },
    [BOOT_STAGE_MEMORY]       = { "memory",       "memory",      BOOT_STAGE_FATAL,       10000 },
    [BOOT_STAGE_BOOT_FILES]   = { "boot files",   "bootfiles",   BOOT_STAGE_RECOVERABLE, 30000 },
    [BOOT_STAGE_HANDOVER]     = { "handover",     "handover",    BOOT_STAGE_FATAL,       10000 },
    [BOOT_STAGE_SCHEDULER]    = { "scheduler",    "scheduler",   BOOT_STAGE_FATAL,       10000 },
    [BOOT_STAGE_PROCESSORS]   = { "processors",   "processors",  BOOT_STAGE_OPTIONAL,    15000 },
    [BOOT_STAGE_CORE_DRIVERS] = { "core drivers", "coredrivers", BOOT_STAGE_OPTIONAL,    20000 },
    [BOOT_STAGE_DEVICES]      = { "devices",      "devices",     BOOT_STAGE_OPTIONAL,    10000 },
    [BOOT_STAGE_STORAGE]      = { "storage",      "storage",     BOOT_STAGE_OPTIONAL,    30000,
                                  true },
    [BOOT_STAGE_NETWORK]      = { "network",      "network",     BOOT_STAGE_OPTIONAL,    10000,
                                  true },
    [BOOT_STAGE_FILE_SYSTEMS] = { "file systems", "filesystems", BOOT_STAGE_RECOVERABLE, 30000 },
    [BOOT_STAGE_SECURITY]     = { "security",     "security",    BOOT_STAGE_RECOVERABLE,  5000 },
};

static struct boot_stage_record records[BOOT_STAGES];
static enum boot_stage current = BOOT_STAGES;          /* none yet */
static uint64_t origin_tsc;                             /* the kernel's first stage */
static uint64_t tsc_hz;                                 /* 0 until the timer knows */
static bool clock_known;            /* atomic: release after tsc_hz is set */
static struct spinlock lock = SPINLOCK_INIT("boot stages");

/* Test options, read once the boot info is there. */
static bool options_read;
static enum boot_stage fail_stage = BOOT_STAGES, stall_stage = BOOT_STAGES;
static bool hang_act_option;        /* bootstage.hang=act (development builds) */

/* Acting on a hung stage (boot_stage_watch_hang). */
static boot_stage_hang_handler_t hang_handler;
static bool hang_acted;             /* atomic */

/* Contained stages' workers (boot_stage_run_workers). Static: a worker
 * that is left running still owns its slot. */
static struct boot_stage_contained worker_runs[BOOT_STAGE_WORKERS_MAX];
static size_t workers_used;         /* written by the boot thread, under lock */
static bool contained_ran[BOOT_STAGES];         /* the boot thread's */
static uint32_t contained_stall_ms; /* bootstage.stall=<this contained stage> */
static bool test_options;           /* bootstage.* honoured (not a release) */

static char rescue_reason[160];

/* ------------------------------------------------------- the pure part -- */

const struct boot_stage_info *boot_stage_info(enum boot_stage stage)
{
    return (unsigned)stage < BOOT_STAGES ? &stages[stage] : NULL;
}

const char *boot_stage_class_name(enum boot_stage_class class)
{
    switch (class) {
    case BOOT_STAGE_FATAL:       return "fatal";
    case BOOT_STAGE_RECOVERABLE: return "recoverable";
    case BOOT_STAGE_OPTIONAL:    return "optional";
    }
    return "?";
}

uint64_t boot_stage_tsc_to_ms(uint64_t origin, uint64_t tsc, uint64_t hz)
{
    if (hz == 0 || tsc <= origin)
        return 0;
    uint64_t d = tsc - origin;
    return d / hz * 1000 + d % hz * 1000 / hz;          /* no overflow */
}

bool boot_stage_overdue(enum boot_stage stage, uint64_t start_ms, uint64_t now_ms)
{
    if ((unsigned)stage >= BOOT_STAGES || now_ms < start_ms)
        return false;
    return now_ms - start_ms > stages[stage].deadline_ms;
}

bool boot_stage_hung(enum boot_stage stage, uint64_t start_ms, uint64_t now_ms)
{
    if ((unsigned)stage >= BOOT_STAGES || now_ms < start_ms)
        return false;
    return now_ms - start_ms > (uint64_t)stages[stage].deadline_ms + BOOT_STAGE_HANG_GRACE_MS;
}

bool boot_stage_hang_mark(enum boot_stage stage, struct boot_stage_record *r,
                          uint64_t now_ms, bool *acted, uint64_t *ran_ms)
{
    *ran_ms = 0;
    if (*acted || !boot_stage_hung(stage, r->start_ms, now_ms))
        return false;
    *ran_ms = now_ms - r->start_ms;
    r->failed = true;
    r->recovered = true;
    ksnprintf(r->problem, sizeof r->problem, "hung: %lu s", *ran_ms / 1000);
    *acted = true;
    return true;
}

void boot_stage_hang_why(enum boot_stage stage, uint64_t ran_ms, const char *boot_thread_wait,
                         char *out, size_t size)
{
    if ((unsigned)stage >= BOOT_STAGES) {
        if (size > 0)
            out[0] = '\0';
        return;
    }
    if (boot_thread_wait != NULL && boot_thread_wait[0] != '\0')
        ksnprintf(out, size, "boot stage '%s' did not finish in %lu s (deadline %u s); "
                  "the boot thread waits for %s", stages[stage].name, ran_ms / 1000,
                  stages[stage].deadline_ms / 1000, boot_thread_wait);
    else
        ksnprintf(out, size, "boot stage '%s' did not finish in %lu s (deadline %u s); "
                  "the boot thread is running", stages[stage].name, ran_ms / 1000,
                  stages[stage].deadline_ms / 1000);
}

enum boot_stage_hang_choice boot_stage_hang_choose(enum boot_stage stage, bool rescue_possible)
{
    if ((unsigned)stage >= BOOT_STAGES || stages[stage].class == BOOT_STAGE_FATAL)
        return BOOT_HANG_STOP_FATAL;
    if (!rescue_possible)
        return BOOT_HANG_STOP_TOO_EARLY;
    return BOOT_HANG_RESCUE;
}

bool boot_stage_ended_late(enum boot_stage stage, uint64_t took_ms, bool waits_cut,
                           uint64_t before_waits_ms)
{
    if ((unsigned)stage >= BOOT_STAGES)
        return false;
    /* A contained stage whose waits were cut stopped AT its deadline, by
     * design: the cut itself (the timer's wake-up, then the warnings that
     * report it) runs a few ms past it and is not an overrun (K448). It
     * ran over only if its own work before the waits already took longer
     * than the deadline. (A stage stuck after the cut is still the
     * watchdog's: it is current until it ends.) */
    if (waits_cut)
        return before_waits_ms > stages[stage].deadline_ms;
    return took_ms > stages[stage].deadline_ms;
}

size_t boot_stage_problem_line(enum boot_stage stage, const char *problem, char *out,
                               size_t size)
{
    if (size == 0)
        return 0;
    if ((unsigned)stage >= BOOT_STAGES || problem == NULL) {
        out[0] = '\0';
        return 0;
    }
    const struct boot_stage_info *i = &stages[stage];
    /* The class's answer is said here, once: a problem's own text says
     * what went wrong, never what the boot does about it (K448). */
    switch (i->class) {
    case BOOT_STAGE_FATAL:
        return ksnprintf(out, size, "boot stage '%s' failed: %s", i->name, problem);
    case BOOT_STAGE_RECOVERABLE:
        return ksnprintf(out, size, "Boot stage: %s FAILED - %s. No services start: the "
                         "rescue console opens instead", i->name, problem);
    case BOOT_STAGE_OPTIONAL:
        return ksnprintf(out, size, "Boot stage: %s had a problem - %s. The boot goes on "
                         "(an optional stage)", i->name, problem);
    }
    out[0] = '\0';
    return 0;
}

void boot_stage_left_behind_problem(uint32_t longest_ms, const char *names, char *out,
                                    size_t size)
{
    if (size == 0)
        return;
    /* What happened only: boot_stage_problem_line adds that the boot goes
     * on. (tests/boot-stage-test.sh looks for this sentence.) */
    ksnprintf(out, size, "did not finish within its deadline of %u ms (%s)", longest_ms,
              names != NULL ? names : "");
}

enum boot_stage boot_stage_from_option(const char *cmdline, const char *what)
{
    if (cmdline == NULL)
        return BOOT_STAGES;
    char word[64];
    /* Not "early": the boot info (and so the options) comes inside it. */
    for (unsigned s = BOOT_STAGE_EARLY + 1; s < BOOT_STAGES; s++) {
        ksnprintf(word, sizeof word, "bootstage.%s=%s", what, stages[s].option);
        if (boot_cmdline_contains(cmdline, word))
            return (enum boot_stage)s;
    }
    return BOOT_STAGES;
}

bool boot_stage_now(enum boot_stage *stage, uint64_t *start_ms)
{
    /* No lock (an NMI may ask): two loads; a stage that changed in
     * between gives the new stage with the old start, harmless for a
     * watcher that counts in tens of seconds. */
    enum boot_stage s = __atomic_load_n(&current, __ATOMIC_ACQUIRE);
    if (s >= BOOT_STAGES || !__atomic_load_n(&clock_known, __ATOMIC_ACQUIRE))
        return false;
    *stage = s;
    *start_ms = __atomic_load_n(&records[s].start_ms, __ATOMIC_RELAXED);
    return true;
}

enum boot_worker_outcome boot_stage_worker_outcome(const struct boot_stage_worker_record *r)
{
    if (r->abandoned)
        return r->finished ? BOOT_WORKER_FINISHED_LATE : BOOT_WORKER_ABANDONED;
    return r->finished ? BOOT_WORKER_IN_TIME : BOOT_WORKER_RUNNING;
}

enum boot_stage_outcome boot_stage_outcome_of(enum boot_stage stage,
                                              const struct boot_stage_record *r,
                                              uint64_t took_ms, bool workers_all_finished)
{
    if ((unsigned)stage >= BOOT_STAGES || r->start_tsc == 0)
        return BOOT_STAGE_NOT_RUN;
    /* The strongest first: a hang that was acted on says more than its
     * lateness, and an abandoned worker more than the stage's time (the
     * stage itself ended in time: it stopped waiting at the deadline). */
    if (r->recovered)
        return BOOT_STAGE_RECOVERY;
    if (r->abandoned)
        return workers_all_finished ? BOOT_STAGE_FINISHED_LATE : BOOT_STAGE_ABANDONED;
    if (r->end_tsc == 0)
        return BOOT_STAGE_RUNNING;
    if (r->late || took_ms > stages[stage].deadline_ms)
        return BOOT_STAGE_OVERRAN;
    return BOOT_STAGE_IN_TIME;
}

void boot_stage_record_get(enum boot_stage stage, struct boot_stage_record *out)
{
    if ((unsigned)stage >= BOOT_STAGES) {
        memset(out, 0, sizeof *out);
        return;
    }
    uint64_t flags = spin_lock_irqsave(&lock);
    *out = records[stage];
    spin_unlock_irqrestore(&lock, flags);
}

/* ---------------------------------------------------------- the clock -- */

static uint64_t now_tsc(void)
{
    uint64_t flags = irq_save();
    uint64_t t = tsc_read_synced();
    irq_restore(flags);
    return t;
}

/* Is the counter's rate known (and tsc_hz set)? */
static bool clock_is_known(void)
{
    return __atomic_load_n(&clock_known, __ATOMIC_ACQUIRE);
}

/* Log a stage that has ended (the clock's rate is known). The record is
 * marked and read under the lock - boot_stage_record_get may copy it at
 * the same time - and the line is written after it is let go. */
static void log_ended(enum boot_stage s)
{
    if (!clock_is_known())
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    struct boot_stage_record *r = &records[s];
    if (r->logged || r->end_tsc == 0) {
        spin_unlock_irqrestore(&lock, flags);
        return;
    }
    r->logged = true;
    uint64_t from = boot_stage_tsc_to_ms(origin_tsc, r->start_tsc, tsc_hz);
    uint64_t to = boot_stage_tsc_to_ms(origin_tsc, r->end_tsc, tsc_hz);
    /* The boot thread may end a stage on another CPU than it began it,
     * and the CPUs' counters agree only to within their sync: a very
     * short stage can seem to end before it began. */
    uint64_t took = to > from ? to - from : 0;
    /* A contained stage: how long its own work took before its waits. */
    uint64_t waits = r->waits_tsc != 0 ? boot_stage_tsc_to_ms(origin_tsc, r->waits_tsc, tsc_hz)
                                       : to;
    uint64_t before_waits = waits > from ? waits - from : 0;
    r->late = boot_stage_ended_late(s, took, r->abandoned, before_waits);
    bool late = r->late, failed = r->failed, cut = r->abandoned;
    spin_unlock_irqrestore(&lock, flags);
    if (cut && !late)
        /* Its warnings said what was left behind; this is the time only. */
        klog_info("Boot stage: %s - %lu ms (from %lu to %lu ms), stopped waiting at its "
                  "deadline of %u ms", stages[s].name, took, from, to, stages[s].deadline_ms);
    else if (late)
        klog_warn("Boot stage: %s - %lu ms (from %lu to %lu ms), over its deadline of %u ms",
                  stages[s].name, took, from, to, stages[s].deadline_ms);
    else
        klog_info("Boot stage: %s - %lu ms (from %lu to %lu ms)%s", stages[s].name, took,
                  from, to, failed ? ", failed" : "");
}

void boot_stage_clock_ready(void)
{
    uint64_t hz = timer_tsc_hz();
    if (hz == 0) {
        klog_detail("Boot stage: the counter's rate is not known; stages are not timed");
        return;
    }
    uint64_t flags = spin_lock_irqsave(&lock);
    tsc_hz = hz;
    __atomic_store_n(&clock_known, true, __ATOMIC_RELEASE);
    if (current < BOOT_STAGES)
        records[current].start_ms = timer_uptime_ms();  /* watched from now */
    spin_unlock_irqrestore(&lock, flags);
    for (unsigned s = 0; s < BOOT_STAGES; s++)
        log_ended((enum boot_stage)s);
}

/* --------------------------------------------------------- the stages -- */

static void read_options(void)
{
    const char *cmdline = boot_info()->cmdline;
    fail_stage = boot_stage_from_option(cmdline, "fail");
    stall_stage = boot_stage_from_option(cmdline, "stall");
    hang_act_option = boot_cmdline_contains(cmdline, "bootstage.hang=act");
    test_options = boot_policy_built() != BOOT_POLICY_RELEASE;
    /* Any bootstage.fail= or bootstage.stall= word - a stage's or a
     * worker's (those are only looked up when the worker starts). */
    bool asked = cmdline != NULL && (strstr(cmdline, "bootstage.fail=") != NULL ||
                                     strstr(cmdline, "bootstage.stall=") != NULL);
    if (asked && !test_options) {
        klog_warn("Boot stage: 'bootstage.fail' and 'bootstage.stall' ignored - a release "
                  "build does not test its boot");
        fail_stage = stall_stage = BOOT_STAGES;
    }
    /* Last, with release: the watchdog thread reads the options once it
     * sees this (the outside audit of src/boot). */
    __atomic_store_n(&options_read, true, __ATOMIC_RELEASE);
}

/* Does this build act on a hung stage (or only report it)? */
static bool acts_on_hang(void)
{
    return boot_policy_built() == BOOT_POLICY_RELEASE || hang_act_option;
}

/* How long bootstage.stall makes `stage` sleep: past its deadline, and
 * past the grace too when hung stages are acted on (to test that). */
static uint32_t stall_ms_for(enum boot_stage stage)
{
    uint32_t ms = stages[stage].deadline_ms + 3000;
    if (acts_on_hang())
        ms += BOOT_STAGE_HANG_GRACE_MS + 10000;
    return ms;
}

void boot_stage_begin(enum boot_stage stage)
{
    uint64_t t = now_tsc();
    if (origin_tsc == 0)
        origin_tsc = t;
    enum boot_stage ended;
    uint64_t flags = spin_lock_irqsave(&lock);
    ended = current;
    if (ended < BOOT_STAGES)
        records[ended].end_tsc = t;
    if ((unsigned)stage < BOOT_STAGES) {
        records[stage].start_tsc = t;
        records[stage].start_ms = clock_is_known() ? timer_uptime_ms() : 0;
    }
    __atomic_store_n(&current, stage, __ATOMIC_RELEASE);   /* boot_stage_now: acquire */
    spin_unlock_irqrestore(&lock, flags);
    if (ended < BOOT_STAGES)
        log_ended(ended);
    if ((unsigned)stage >= BOOT_STAGES || stage == BOOT_STAGE_EARLY)
        return;                         /* the boot info isn't there before */

    if (!options_read)
        read_options();
    if (stage == stall_stage) {
        if (clock_is_known() && stage >= BOOT_STAGE_PROCESSORS) {
            uint32_t ms = stall_ms_for(stage);
            if (stages[stage].contained) {
                contained_stall_ms = ms;                /* in its workers */
            } else {
                klog_info("Boot stage: %s stalls for %u ms (bootstage.stall)",
                          stages[stage].name, ms);
                thread_sleep_ms(ms);
            }
        } else {
            klog_warn("Boot stage: %s can't stall - only stages from 'processors' on can",
                      stages[stage].name);
        }
    }
    if (stage == fail_stage)
        boot_stage_fail("it was made to fail (bootstage.fail)");
}

void boot_stage_fail(const char *format, ...)
{
    enum boot_stage s = current;
    if ((unsigned)s >= BOOT_STAGES)
        return;
    char problem[sizeof records[0].problem];
    va_list args;
    va_start(args, format);
    kvsnprintf(problem, sizeof problem, format, args);
    va_end(args);

    uint64_t flags = spin_lock_irqsave(&lock);
    records[s].failed = true;
    if (records[s].problem[0] == '\0')
        strlcpy(records[s].problem, problem, sizeof records[s].problem);
    spin_unlock_irqrestore(&lock, flags);

    const struct boot_stage_info *i = &stages[s];
    char line[sizeof problem + 128];
    boot_stage_problem_line(s, problem, line, sizeof line);
    switch (i->class) {
    case BOOT_STAGE_FATAL:
        panic("%s", line);
    case BOOT_STAGE_RECOVERABLE:
        klog_fail("%s", line);
        if (rescue_reason[0] == '\0')
            ksnprintf(rescue_reason, sizeof rescue_reason, "boot stage '%s' failed: %s",
                      i->name, problem);
        break;
    case BOOT_STAGE_OPTIONAL:
        klog_warn("%s", line);
        break;
    }
}

uint64_t boot_stage_total_ms(void)
{
    if (!clock_is_known())
        return 0;
    uint64_t last = 0;
    uint64_t flags = spin_lock_irqsave(&lock);
    for (unsigned s = 0; s < BOOT_STAGES; s++)
        if (records[s].end_tsc > last)
            last = records[s].end_tsc;
    spin_unlock_irqrestore(&lock, flags);
    return boot_stage_tsc_to_ms(origin_tsc, last, tsc_hz);
}

void boot_stage_slowest(size_t count, char *out, size_t size)
{
    if (size == 0)
        return;
    out[0] = '\0';
    if (!clock_is_known())
        return;
    uint64_t took[BOOT_STAGES];
    uint64_t flags = spin_lock_irqsave(&lock);
    for (unsigned s = 0; s < BOOT_STAGES; s++) {
        const struct boot_stage_record *r = &records[s];
        uint64_t from = boot_stage_tsc_to_ms(origin_tsc, r->start_tsc, tsc_hz);
        uint64_t to = boot_stage_tsc_to_ms(origin_tsc, r->end_tsc, tsc_hz);
        took[s] = r->start_tsc != 0 && r->end_tsc != 0 && to > from ? to - from : 0;
    }
    spin_unlock_irqrestore(&lock, flags);
    bool used[BOOT_STAGES] = { false };
    size_t at = 0;
    for (size_t n = 0; n < count && n < BOOT_STAGES; n++) {
        unsigned best = BOOT_STAGES;
        for (unsigned s = 0; s < BOOT_STAGES; s++)
            if (!used[s] && took[s] > 0 && (best == BOOT_STAGES || took[s] > took[best]))
                best = s;
        if (best == BOOT_STAGES)
            break;                      /* fewer stages took any time */
        used[best] = true;
        size_t w = ksnprintf(out + at, size - at, "%s%s %lu ms", n > 0 ? ", " : "",
                             stages[best].name, took[best]);
        if (w >= size - at) {
            out[at] = '\0';             /* no half entry: the whole ones only */
            break;
        }
        at += w;
    }
}

const char *boot_stage_rescue_reason(void)
{
    return rescue_reason[0] != '\0' ? rescue_reason : NULL;
}

bool boot_stage_watch(uint64_t now_ms, const char *boot_thread_wait, char *out, size_t size,
                      uint64_t *seconds)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    enum boot_stage s = current;
    bool report = false;
    uint64_t start_ms = 0;
    if (s < BOOT_STAGES && clock_is_known() && !records[s].overdue_reported &&
        boot_stage_overdue(s, records[s].start_ms, now_ms)) {
        records[s].overdue_reported = true;
        start_ms = records[s].start_ms;
        report = true;
    }
    spin_unlock_irqrestore(&lock, flags);
    if (!report)
        return false;
    const struct boot_stage_info *i = &stages[s];
    uint64_t ran_ms = now_ms - start_ms;
    *seconds = ran_ms / 1000;
    /* Short: it is a watchdog event (96 characters). `boot_thread_wait`
     * comes quoted when it is a wait queue's name. */
    if (boot_thread_wait != NULL && boot_thread_wait[0] != '\0')
        ksnprintf(out, size, "boot stage '%s' late: %lu.%lus, deadline %us; main waits for %s",
                  i->name, *seconds, ran_ms % 1000 / 100, i->deadline_ms / 1000,
                  boot_thread_wait);
    else
        ksnprintf(out, size, "boot stage '%s' late: %lu.%lus, deadline %us; main is running",
                  i->name, *seconds, ran_ms % 1000 / 100, i->deadline_ms / 1000);
    return true;
}

/* -------------------------------------------------- contained stages -- */

/* How long ago (ms) `tsc` was, by the stages' clock; 0 without a rate. */
static uint64_t tsc_ms_since(uint64_t from_tsc, uint64_t to_tsc)
{
    if (!clock_is_known() || to_tsc <= from_tsc)
        return 0;
    return boot_stage_tsc_to_ms(from_tsc, to_tsc, tsc_hz);
}

static int contained_worker(void *argument)
{
    struct boot_stage_contained *run = argument;
    if (run->stall_ms > 0) {
        /* (The words "its worker stalls" are what tests/boot-stage-test.sh
         * looks for.) */
        klog_info("Boot stage: its worker stalls for %u ms (bootstage.stall): %s", run->stall_ms,
                  run->record.name);
        thread_sleep_ms(run->stall_ms);
    }
    if (run->work != NULL)
        run->work(run->argument);
    uint64_t end = now_tsc();
    uint64_t flags = spin_lock_irqsave(&lock);
    run->record.end_tsc = end;
    run->record.finished = true;
    bool late = run->record.abandoned;
    struct boot_stage_worker_record r = run->record;
    spin_unlock_irqrestore(&lock, flags);
    if (late)
        /* Not a problem of its own: the stage's warning said the boot
         * went on without it. Now what it started is there after all. */
        klog_info("Boot stage: %s: worker '%s' finished late, %lu ms after it started "
                  "(its deadline: %u ms); what it started is kept",
                  (unsigned)r.stage < BOOT_STAGES ? stages[r.stage].name : "test", r.name,
                  tsc_ms_since(r.start_tsc, r.end_tsc), r.deadline_ms);
    semaphore_up(&run->done);           /* static: fine even once abandoned */
    return 0;
}

/* Tests: the next `n` worker threads are refused, as when RAM is out. */
static uint32_t threads_to_refuse;          /* __atomic */

void boot_stage_test_refuse_threads(uint32_t n)
{
    __atomic_store_n(&threads_to_refuse, n, __ATOMIC_RELEASE);
}

static bool refuse_thread(void)
{
    uint32_t left = __atomic_load_n(&threads_to_refuse, __ATOMIC_ACQUIRE);
    while (left > 0)
        if (__atomic_compare_exchange_n(&threads_to_refuse, &left, left - 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return true;
    return false;
}

size_t boot_stage_contain_from(struct boot_stage_contained *runs, size_t count,
                               uint64_t start_ms)
{
    /* Every worker first, so they run side by side; then the waits, each
     * until its own deadline from `start_ms` (the stage's start, for a
     * stage's workers: so its waits end by the stage's deadline). */
    bool not_started[BOOT_STAGE_WORKERS_MAX] = { false };
    KASSERT(count <= BOOT_STAGE_WORKERS_MAX);
    for (size_t i = 0; i < count; i++) {
        struct boot_stage_contained *run = &runs[i];
        semaphore_init(&run->done, 0, "boot stage worker");
        uint64_t flags = spin_lock_irqsave(&lock);
        run->record.deadline_ms = run->deadline_ms;
        run->record.start_tsc = now_tsc();
        run->record.end_tsc = 0;
        run->record.finished = run->record.abandoned = false;
        spin_unlock_irqrestore(&lock, flags);
        char name[THREAD_NAME_MAX];
        ksnprintf(name, sizeof name, "boot: %s", run->record.name);
        struct thread *t = refuse_thread() ? NULL : thread_create(name, contained_worker, run);
        if (t == NULL) {
            /* No memory for a thread. It used to run here, in the boot
             * thread, without its time limit - and the storage and
             * network stages come before rescue is possible, so one hung
             * controller then stopped the boot for good (outside review
             * of kernel.c, 1 January 2027). Left out instead: its devices
             * stay off, the boot goes on, and the record says it never
             * ran (abandoned below, never finished). The system stick is
             * on USB, which is not a contained stage. */
            not_started[i] = true;
            klog_warn("Boot stage: %s: no thread for its worker (out of memory): not started, "
                      "its devices stay off; the boot goes on", run->record.name);
            continue;
        }
        thread_detach(t);
    }
    size_t finished = 0;
    for (size_t i = 0; i < count; i++) {
        struct boot_stage_contained *run = &runs[i];
        uint64_t due = start_ms + run->deadline_ms, now = timer_uptime_ms();
        if (not_started[i])
            ;                           /* nothing runs it: no wait */
        else if (due > now)
            (void)semaphore_down_timeout(&run->done, due - now);
        else
            (void)semaphore_trydown(&run->done);
        /* The record decides, not the semaphore: a worker that finished
         * between the timeout and here still counts as in time. */
        uint64_t flags = spin_lock_irqsave(&lock);
        bool done = run->record.finished;
        if (!done)
            run->record.abandoned = true;
        spin_unlock_irqrestore(&lock, flags);
        finished += done;
    }
    return finished;
}

size_t boot_stage_contain_all(struct boot_stage_contained *runs, size_t count)
{
    return boot_stage_contain_from(runs, count, timer_uptime_ms());
}

bool boot_stage_contain(struct boot_stage_contained *run, const char *name,
                        uint32_t deadline_ms)
{
    strlcpy(run->record.name, name, sizeof run->record.name);
    run->record.stage = BOOT_STAGES;
    run->deadline_ms = deadline_ms;
    return boot_stage_contain_all(run, 1) == 1;
}

void boot_stage_contained_record(const struct boot_stage_contained *run,
                                 struct boot_stage_worker_record *out)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    *out = run->record;
    spin_unlock_irqrestore(&lock, flags);
}

/* bootstage.stall=<option>: this worker stalls past its deadline, then
 * finishes 3 s later (finished late). Development builds only. */
static uint32_t worker_stall_ms(const char *option, uint32_t deadline_ms)
{
    if (!test_options || option == NULL || option[0] == '\0')
        return 0;
    char word[64];
    ksnprintf(word, sizeof word, "bootstage.stall=%s", option);
    return boot_cmdline_contains(boot_info()->cmdline, word) ? deadline_ms + 3000 : 0;
}

bool boot_stage_on_stack(const void *argument, const void *stack, size_t bytes)
{
    uintptr_t a = (uintptr_t)argument, s = (uintptr_t)stack;
    return stack != NULL && a >= s && a - s < bytes;    /* no s + bytes: it can't wrap */
}

size_t boot_stage_run_workers(const struct boot_stage_work *works, size_t count,
                              bool *finished)
{
    enum boot_stage s = current;        /* the boot thread's own: no race */
    KASSERT((unsigned)s < BOOT_STAGES && stages[s].contained &&
            stages[s].class == BOOT_STAGE_OPTIONAL);
    KASSERT(!contained_ran[s]);         /* once per stage per boot */
    contained_ran[s] = true;
    /* A stalled stage with nothing to start (no such device) still
     * stalls, in one empty worker: its answer can be tested anywhere. */
    static const struct boot_stage_work nothing = { NULL, NULL, NULL, NULL, 0 };
    /* bootstage.stall's length, for the stage it names only (it once
     * stalled every contained stage after it too). */
    uint32_t stall_ms = s == stall_stage ? contained_stall_ms : 0;
    bool empty = count == 0;
    if (empty) {
        if (stall_ms == 0)
            return 0;
        works = &nothing;
        count = 1;
    }
    KASSERT(count <= BOOT_STAGE_WORKERS_MAX - workers_used);
    struct boot_stage_contained *runs = &worker_runs[workers_used];
    /* An argument must outlive the call (boot_stage.h): never one on the
     * caller's own stack, which a worker abandoned here would go on
     * reading after the caller returned (G3c). */
    const struct thread *self = thread_current();
    for (size_t i = 0; i < count; i++)
        KASSERT(self == NULL || !boot_stage_on_stack(works[i].argument, self->stack,
                                                     self->stack_pages * PAGE_SIZE));
    for (size_t i = 0; i < count; i++) {
        struct boot_stage_contained *run = &runs[i];
        uint32_t deadline = works[i].deadline_ms != 0 ? works[i].deadline_ms
                                                      : stages[s].deadline_ms;
        KASSERT(deadline <= stages[s].deadline_ms);
        run->work = works[i].work;
        run->argument = works[i].argument;
        run->deadline_ms = deadline;
        run->stall_ms = stall_ms != 0 ? stall_ms
                                                : worker_stall_ms(works[i].option, deadline);
        uint64_t flags = spin_lock_irqsave(&lock);
        memset(&run->record, 0, sizeof run->record);
        strlcpy(run->record.name, empty ? stages[s].option : works[i].name,
                sizeof run->record.name);
        run->record.stage = s;
        run->record.deadline_ms = deadline;
        spin_unlock_irqrestore(&lock, flags);
    }
    /* The workers' deadlines count from the stage's start, as the stage's
     * own and the watchdog's do: the work the stage did before (block_init,
     * the PCI walk) is inside them, and its waits end by its deadline -
     * not that work's few ms past it (K448). Its start is known: a
     * contained stage comes after the timer (boot_stage_clock_ready). */
    uint64_t now_ms = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&lock);
    workers_used += count;              /* the report lists them from now */
    records[s].waits_tsc = now_tsc();
    uint64_t stage_start_ms = records[s].start_ms;
    spin_unlock_irqrestore(&lock, flags);
    if (!clock_is_known() || stage_start_ms == 0 || stage_start_ms > now_ms)
        stage_start_ms = now_ms;        /* no clock at its start: from now */

    size_t in_time = boot_stage_contain_from(runs, count, stage_start_ms);

    /* Who was left behind: each named in a warning, all in the stage's
     * problem (short: the record keeps 96 characters). */
    char names[64] = "";
    uint32_t longest = 0;
    size_t left = 0;
    for (size_t i = 0; i < count; i++) {
        struct boot_stage_worker_record r;
        boot_stage_contained_record(&runs[i], &r);
        if (finished != NULL && !empty)
            finished[i] = !r.abandoned;
        if (!r.abandoned)
            continue;
        left++;
        if (r.deadline_ms > longest)
            longest = r.deadline_ms;
        size_t at = strlen(names);
        ksnprintf(names + at, sizeof names - at, "%s%s", at > 0 ? ", " : "", r.name);
        /* (That the boot goes on is the stage's line to say, once, below.) */
        klog_warn("Boot stage: %s: its worker '%s' did not finish within its deadline of %u ms; "
                  "its devices may still appear later",
                  stages[s].name, r.name, r.deadline_ms);
    }
    if (left == 0)
        return in_time;
    flags = spin_lock_irqsave(&lock);
    records[s].abandoned = true;
    spin_unlock_irqrestore(&lock, flags);
    char problem[sizeof records[0].problem];
    boot_stage_left_behind_problem(longest, names, problem, sizeof problem);
    boot_stage_fail("%s", problem);
    return in_time;
}

size_t boot_stage_worker_count(void)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    size_t n = workers_used;
    spin_unlock_irqrestore(&lock, flags);
    return n;
}

bool boot_stage_worker_get(size_t index, struct boot_stage_worker_record *out)
{
    uint64_t flags = spin_lock_irqsave(&lock);
    bool there = index < workers_used;
    if (there)
        *out = worker_runs[index].record;
    spin_unlock_irqrestore(&lock, flags);
    if (!there)
        memset(out, 0, sizeof *out);
    return there;
}

/* ----------------------------------------------------- the boot report -- */

static uint32_t abi_outcome_of_stage(enum boot_stage_outcome o)
{
    switch (o) {
    case BOOT_STAGE_NOT_RUN:       return HWINFO_BOOT_OUTCOME_NOT_RUN;
    case BOOT_STAGE_RUNNING:       return HWINFO_BOOT_OUTCOME_RUNNING;
    case BOOT_STAGE_IN_TIME:       return HWINFO_BOOT_OUTCOME_IN_TIME;
    case BOOT_STAGE_OVERRAN:       return HWINFO_BOOT_OUTCOME_OVERRAN;
    case BOOT_STAGE_ABANDONED:     return HWINFO_BOOT_OUTCOME_ABANDONED;
    case BOOT_STAGE_FINISHED_LATE: return HWINFO_BOOT_OUTCOME_FINISHED_LATE;
    case BOOT_STAGE_RECOVERY:      return HWINFO_BOOT_OUTCOME_RECOVERY;
    }
    return HWINFO_BOOT_OUTCOME_NOT_RUN;
}

static uint32_t abi_outcome_of_worker(enum boot_worker_outcome o)
{
    switch (o) {
    case BOOT_WORKER_RUNNING:       return HWINFO_BOOT_OUTCOME_RUNNING;
    case BOOT_WORKER_IN_TIME:       return HWINFO_BOOT_OUTCOME_IN_TIME;
    case BOOT_WORKER_ABANDONED:     return HWINFO_BOOT_OUTCOME_ABANDONED;
    case BOOT_WORKER_FINISHED_LATE: return HWINFO_BOOT_OUTCOME_FINISHED_LATE;
    }
    return HWINFO_BOOT_OUTCOME_NOT_RUN;
}

_Static_assert(BOOT_STAGES <= HWINFO_BOOT_STAGES_MAX, "every stage fits the report");
_Static_assert(BOOT_STAGE_WORKERS_MAX <= HWINFO_BOOT_WORKERS_MAX, "every worker fits");
_Static_assert(BOOT_STAGE_WORKER_NAME <= HWINFO_BOOT_NAME, "a worker's name fits");
_Static_assert(sizeof records[0].problem <= HWINFO_BOOT_PROBLEM, "a problem fits");
_Static_assert((unsigned)BOOT_STAGE_FATAL == HWINFO_BOOT_CLASS_FATAL &&
               (unsigned)BOOT_STAGE_RECOVERABLE == HWINFO_BOOT_CLASS_RECOVERABLE &&
               (unsigned)BOOT_STAGE_OPTIONAL == HWINFO_BOOT_CLASS_OPTIONAL,
               "the classes are the ABI's numbers");

void boot_stage_report(struct hwinfo_boot_stages *out, bool root)
{
    /* One consistent copy under the lock (a few KiB of plain copies),
     * then the arithmetic and the strings outside it. */
    static struct boot_stage_record copy[BOOT_STAGES];
    static struct boot_stage_worker_record workers[BOOT_STAGE_WORKERS_MAX];
    static struct spinlock copy_lock = SPINLOCK_INIT("boot report");
    uint64_t outer = spin_lock_irqsave(&copy_lock);     /* the copies are static */
    bool timed = clock_is_known();
    uint64_t flags = spin_lock_irqsave(&lock);
    memcpy(copy, records, sizeof copy);
    size_t nw = workers_used;
    for (size_t i = 0; i < nw; i++)
        workers[i] = worker_runs[i].record;
    spin_unlock_irqrestore(&lock, flags);

    out->stage_count = BOOT_STAGES;
    out->worker_count = (uint32_t)nw;
    out->timed = timed;
    out->total_ms = boot_stage_total_ms();
    bool masked = false;
    for (unsigned s = 0; s < BOOT_STAGES; s++) {
        const struct boot_stage_record *r = &copy[s];
        struct hwinfo_boot_stage *o = &out->stages[s];
        strlcpy(o->name, stages[s].name, sizeof o->name);
        o->deadline_ms = stages[s].deadline_ms;
        o->class = (uint32_t)stages[s].class;
        if (timed && r->start_tsc != 0)
            o->start_ms = boot_stage_tsc_to_ms(origin_tsc, r->start_tsc, tsc_hz);
        if (timed && r->end_tsc != 0)
            o->end_ms = boot_stage_tsc_to_ms(origin_tsc, r->end_tsc, tsc_hz);
        uint64_t took = o->end_ms > o->start_ms ? o->end_ms - o->start_ms : 0;
        bool all_finished = true;
        for (size_t w = 0; w < nw; w++)
            if (workers[w].stage == (enum boot_stage)s && workers[w].abandoned &&
                !workers[w].finished)
                all_finished = false;
        o->outcome = abi_outcome_of_stage(
            boot_stage_outcome_of((enum boot_stage)s, r, took, all_finished));
        o->flags = (r->failed ? HWINFO_BOOT_STAGE_FAILED : 0) |
                   (stages[s].contained ? HWINFO_BOOT_STAGE_CONTAINED : 0) |
                   (r->overdue_reported ? HWINFO_BOOT_STAGE_WATCHDOG : 0);
        if (root)
            strlcpy(o->problem, r->problem, sizeof o->problem);
        else
            masked |= r->problem[0] != '\0';
    }
    for (size_t w = 0; w < nw; w++) {
        const struct boot_stage_worker_record *r = &workers[w];
        struct hwinfo_boot_worker *o = &out->workers[w];
        strlcpy(o->name, r->name, sizeof o->name);
        o->stage = (uint32_t)r->stage;
        o->outcome = abi_outcome_of_worker(boot_stage_worker_outcome(r));
        o->deadline_ms = r->deadline_ms;
        if (timed && r->start_tsc != 0)
            o->start_ms = boot_stage_tsc_to_ms(origin_tsc, r->start_tsc, tsc_hz);
        if (timed && r->end_tsc != 0)
            o->end_ms = boot_stage_tsc_to_ms(origin_tsc, r->end_tsc, tsc_hz);
    }
    spin_unlock_irqrestore(&copy_lock, outer);
    if (masked)
        out->h.flags |= HWINFO_FLAG_MASKED;
}

/* ------------------------------------------------------- hung stages -- */

void boot_stage_on_hang(boot_stage_hang_handler_t handler)
{
    KASSERT(hang_handler == NULL && handler != NULL);
    hang_handler = handler;
}

bool boot_stage_hang_acted(void)
{
    return __atomic_load_n(&hang_acted, __ATOMIC_ACQUIRE);
}

void boot_stage_watch_hang(uint64_t now_ms, const char *boot_thread_wait)
{
    if (!__atomic_load_n(&options_read, __ATOMIC_ACQUIRE) || !acts_on_hang() ||
        hang_handler == NULL || boot_stage_hang_acted())
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    enum boot_stage s = current;
    uint64_t ran_ms = 0;
    /* Decided under the lock the boot thread takes to leave its last
     * stage (boot_stage_begin): either it left first, and this stage is
     * not current, or it sees hang_acted as it leaves and starts no
     * services beside the rescue console (the outside audit of src/boot:
     * set after the unlock, both could run). Marked once only
     * (boot_stage_hang_mark: a second hung round finds `acted`). */
    bool acted = __atomic_load_n(&hang_acted, __ATOMIC_ACQUIRE);
    bool hung = s < BOOT_STAGES && clock_is_known() &&
                boot_stage_hang_mark(s, &records[s], now_ms, &acted, &ran_ms);
    if (hung)
        __atomic_store_n(&hang_acted, true, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&lock, flags);
    if (!hung)
        return;
    char why[160];
    boot_stage_hang_why(s, ran_ms, boot_thread_wait, why, sizeof why);
    hang_handler(s, why);
}
