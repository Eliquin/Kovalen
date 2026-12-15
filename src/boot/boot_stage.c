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
 */
#include "boot/boot_stage.h"
#include "boot/boot_info.h"
#include "boot/boot_policy.h"
#include "arch/x86_64/tsc.h"
#include "arch/x86_64/cpu.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "sync/semaphore.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/panic.h"
#include "lib/string.h"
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

/* A contained stage's work (boot_stage_run_contained). Static, one per
 * stage: a worker that is left running still owns its slot. */
static struct boot_stage_contained contained_runs[BOOT_STAGES];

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
    r->late = took > stages[s].deadline_ms;
    bool late = r->late, failed = r->failed;
    spin_unlock_irqrestore(&lock, flags);
    if (late)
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
    options_read = true;
    const char *cmdline = boot_info()->cmdline;
    fail_stage = boot_stage_from_option(cmdline, "fail");
    stall_stage = boot_stage_from_option(cmdline, "stall");
    hang_act_option = boot_cmdline_contains(cmdline, "bootstage.hang=act");
    if ((fail_stage < BOOT_STAGES || stall_stage < BOOT_STAGES) &&
        boot_policy_built() == BOOT_POLICY_RELEASE) {
        klog_warn("Boot stage: 'bootstage.fail' and 'bootstage.stall' ignored - a release "
                  "build does not test its boot");
        fail_stage = stall_stage = BOOT_STAGES;
    }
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
    current = stage;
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
                contained_runs[stage].stall_ms = ms;    /* in its worker */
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
    switch (i->class) {
    case BOOT_STAGE_FATAL:
        panic("boot stage '%s' failed: %s", i->name, problem);
    case BOOT_STAGE_RECOVERABLE:
        klog_fail("Boot stage: %s FAILED - %s. No services start: the rescue console opens "
                  "instead", i->name, problem);
        if (rescue_reason[0] == '\0')
            ksnprintf(rescue_reason, sizeof rescue_reason, "boot stage '%s' failed: %s",
                      i->name, problem);
        break;
    case BOOT_STAGE_OPTIONAL:
        klog_warn("Boot stage: %s had a problem - %s. The boot goes on (an optional stage)",
                  i->name, problem);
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

static int contained_worker(void *argument)
{
    struct boot_stage_contained *run = argument;
    if (run->stall_ms > 0) {
        klog_info("Boot stage: its worker stalls for %u ms (bootstage.stall)", run->stall_ms);
        thread_sleep_ms(run->stall_ms);
    }
    run->work(run->argument);
    semaphore_up(&run->done);           /* static: fine even once abandoned */
    return 0;
}

bool boot_stage_contain(struct boot_stage_contained *run, const char *name,
                        uint32_t deadline_ms)
{
    semaphore_init(&run->done, 0, "boot stage worker");
    struct thread *t = thread_create(name, contained_worker, run);
    if (t == NULL) {
        /* No memory for a thread: the work still has to happen. Here, as
         * before stages were contained - only the time limit is lost. */
        klog_warn("Boot stage: %s: no thread for its worker (out of memory); it runs in the "
                  "boot thread, without a time limit", name);
        (void)contained_worker(run);
        return true;
    }
    thread_detach(t);
    return semaphore_down_timeout(&run->done, deadline_ms) == 0;
}

bool boot_stage_run_contained(void (*work)(void *argument), void *argument)
{
    enum boot_stage s = current;        /* the boot thread's own: no race */
    KASSERT((unsigned)s < BOOT_STAGES && stages[s].contained &&
            stages[s].class == BOOT_STAGE_OPTIONAL);
    struct boot_stage_contained *run = &contained_runs[s];
    KASSERT(!run->used);                /* once per stage per boot */
    run->used = true;
    run->work = work;
    run->argument = argument;
    char name[THREAD_NAME_MAX];
    ksnprintf(name, sizeof name, "boot: %s", stages[s].name);
    if (boot_stage_contain(run, name, stages[s].deadline_ms))
        return true;
    uint64_t flags = spin_lock_irqsave(&lock);
    records[s].abandoned = true;
    spin_unlock_irqrestore(&lock, flags);
    boot_stage_fail("did not finish within its deadline of %u ms; the boot goes on without it "
                    "(its devices may still appear later)", stages[s].deadline_ms);
    return false;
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
    if (!options_read || !acts_on_hang() || hang_handler == NULL || boot_stage_hang_acted())
        return;
    uint64_t flags = spin_lock_irqsave(&lock);
    enum boot_stage s = current;
    bool hung = s < BOOT_STAGES && clock_is_known() &&
                boot_stage_hung(s, records[s].start_ms, now_ms);
    uint64_t ran_ms = hung ? now_ms - records[s].start_ms : 0;
    if (hung) {
        records[s].failed = true;
        ksnprintf(records[s].problem, sizeof records[s].problem, "hung: %lu s", ran_ms / 1000);
    }
    spin_unlock_irqrestore(&lock, flags);
    if (!hung)
        return;
    __atomic_store_n(&hang_acted, true, __ATOMIC_RELEASE);
    char why[160];
    if (boot_thread_wait != NULL && boot_thread_wait[0] != '\0')
        ksnprintf(why, sizeof why, "boot stage '%s' did not finish in %lu s (deadline %u s); "
                  "the boot thread waits for %s", stages[s].name, ran_ms / 1000,
                  stages[s].deadline_ms / 1000, boot_thread_wait);
    else
        ksnprintf(why, sizeof why, "boot stage '%s' did not finish in %lu s (deadline %u s); "
                  "the boot thread is running", stages[s].name, ran_ms / 1000,
                  stages[s].deadline_ms / 1000);
    hang_handler(s, why);
}
