/*
 * boot_stage.h - the kernel's part of the boot, in named stages (Boot
 * hardening item 4).
 *
 * The kernel's start is cut into stages, one after the other, from its
 * first instruction to "Boot complete": early, memory, boot files,
 * handover, scheduler, processors, core drivers, devices, storage,
 * network, file systems, security. (After that, process 1 times each
 * service - `initk: <name>: <old> -> <new>` - and boot_timing.h the login
 * screen and the desktop.)
 *
 * Each stage has
 *   - a start and an end, logged when it ends:
 *       "Boot stage: storage - 41 ms (from 212 to 253 ms)"
 *     timed from the kernel's first instruction by the CPU's time-stamp
 *     counter, so even the stages before the timer runs get their times
 *     (logged once the timer knows the counter's rate);
 *   - a DEADLINE, generous: a working machine is far below it, even in
 *     QEMU without KVM. A stage still running past it is reported by the
 *     watchdog - which now starts as soon as the scheduler and the timer
 *     can carry it, before the drivers - as soon as it is late, with
 *     what the boot thread waits for: a hang in a driver's start is seen
 *     on the screen, not just a frozen progress bar. One that ends late
 *     is logged as such;
 *   - a CLASS, the answer when the stage fails (boot_stage_fail):
 *       fatal        stop with a report (a kernel crash report: memory
 *                    or the CPU tables the kernel can't run without);
 *       recoverable  the boot goes on to the rescue console instead of
 *                    process 1 (the boot files, the file systems);
 *       optional     logged, the boot goes on without it (a processor
 *                    that did not start, no display, no network).
 *
 * CONTAINED stages (storage, network: optional ones whose work is a
 * device's start) run that work in WORKER threads, side by side - one
 * per disk controller driver (AHCI, NVMe), one per network adapter - and
 * the boot thread waits for each at most until its own deadline
 * (boot_stage_run_workers). A disk or network controller that never
 * answers then costs the boot that deadline, not the boot, and not the
 * other controllers: they start next to it, and what they found is kept.
 * Their deadlines count from the stage's start, so its waits end by the
 * stage's deadline. The stage is recorded as "did not finish" naming the
 * worker, a warning says so, and the boot goes on. Such a stage stopped
 * at its deadline; it is logged "over its deadline" only if its own work
 * before the waits already took longer (boot_stage_ended_late). The worker is left to finish, or not,
 * on its own; if it does, that is recorded too ("finished late") and
 * what it started is kept. If it finishes after the DMA lockdown
 * (security stage), its device has been blocked already: the safe side -
 * a late driver gets less, never more.
 *
 * THE BOOT REPORT. Every stage's start, end, deadline and OUTCOME - in
 * time, over its deadline, abandoned (a worker was left running),
 * finished late (every worker left running finished after all), or
 * recovery (the hang answer) - and every worker's, are kept for the
 * machine-readable report: SYS_HWINFO's HWINFO_BOOT_STAGES
 * (abi/hwinfo.h, boot_stage_report), which the shell's `boot` shows.
 *
 * A HUNG STAGE - any other one still running at its deadline plus
 * BOOT_STAGE_HANG_GRACE_MS - is acted on, not only reported, in a release
 * build (or with `bootstage.hang=act`, to test it): the watchdog calls the
 * handler the kernel set (boot_stage_on_hang), once. kernel.c's answer
 * is the class's: a fatal stage stops with a report naming the stage and
 * what the boot thread waits for; any other opens the rescue console in a
 * thread of its own, so the machine can still be used and the log read -
 * once the file system is up. Before that a rescue console has nothing
 * to run with, and the report is the answer there too.
 * A development build only reports, so a hang can be looked at where it
 * is (the `threads` command, a crash dump).
 *
 * The boot options `bootstage.fail=<stage>` and `bootstage.stall=<stage>`
 * make a stage fail, or take longer than its deadline (by sleeping, once
 * the scheduler runs; with bootstage.hang=act long enough to be acted
 * on), to test the answers (tests/boot-stage-test.sh). A contained stage
 * stalls in its workers (in one empty worker if it has nothing to
 * start). Every stage but "early" can be named (the options are read
 * inside it). `bootstage.stall=<worker>` ("ahci", "nvme", "net0", ...)
 * stalls one worker past its deadline and lets it finish 3 s later: the
 * others must still start, and it must be recorded as finished late. A
 * release build ignores them all.
 */
#ifndef BOOT_BOOT_STAGE_H
#define BOOT_BOOT_STAGE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "sync/semaphore.h"

enum boot_stage {
    BOOT_STAGE_EARLY,           /* serial, boot info, screen, CPU tables */
    BOOT_STAGE_MEMORY,          /* physical, virtual memory, own stack   */
    BOOT_STAGE_BOOT_FILES,      /* symbols, every boot file's hash       */
    BOOT_STAGE_HANDOVER,        /* processors parked, memory back, heap  */
    BOOT_STAGE_SCHEDULER,       /* threads, timer, user mode, interrupts */
    BOOT_STAGE_PROCESSORS,      /* the other CPUs start                  */
    BOOT_STAGE_CORE_DRIVERS,    /* input, display, ACPI, PCI, IOMMU      */
    BOOT_STAGE_DEVICES,         /* USB, sound                            */
    BOOT_STAGE_STORAGE,         /* disk controllers and disks            */
    BOOT_STAGE_NETWORK,         /* network adapters and the stack        */
    BOOT_STAGE_FILE_SYSTEMS,    /* /, /bin, /tmp, the disks, /home       */
    BOOT_STAGE_SECURITY,        /* DMA locked down                       */
    BOOT_STAGES
};

enum boot_stage_class {
    BOOT_STAGE_FATAL = 1,
    BOOT_STAGE_RECOVERABLE,
    BOOT_STAGE_OPTIONAL,
};

struct boot_stage_info {
    const char *name;           /* "file systems" */
    const char *option;         /* its word in bootstage.*=: "filesystems" */
    enum boot_stage_class class;
    uint32_t deadline_ms;
    bool contained;             /* its work runs in a worker (see above) */
};

/* The table (boot_stage.c), indexed by enum boot_stage. */
const struct boot_stage_info *boot_stage_info(enum boot_stage stage);
const char *boot_stage_class_name(enum boot_stage_class class);

/* The boot thread: `stage` starts now, and the one before it ends. The
 * stages come in order; BOOT_STAGES ends the last one. */
void boot_stage_begin(enum boot_stage stage);

/* The current stage failed: what happens is its class's answer (fatal
 * stops here). `format` says what failed. */
void boot_stage_fail(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* The timer knows the counter's rate: log the stages that ended before. */
void boot_stage_clock_ready(void);

/* From the kernel's first instruction to the end of the last stage that
 * ended, in ms; 0 if not known (no clock rate). */
uint64_t boot_stage_total_ms(void);

/* "storage 41 ms, network 12 ms, file systems 9 ms": the `count` stages
 * that took longest, slowest first, into `out` (empty without a clock
 * rate). For the "Boot complete" line. */
void boot_stage_slowest(size_t count, char *out, size_t size);

/* A recoverable stage failed: why, for the rescue console; else NULL. */
const char *boot_stage_rescue_reason(void);

/* From the watchdog, once a round: true once, when the running stage is
 * past its deadline, with the sentence for the watchdog's event in `out`
 * and how long it has run in *seconds. `boot_thread_wait` is what the
 * boot thread waits for ("" or NULL: it runs). */
bool boot_stage_watch(uint64_t now_ms, const char *boot_thread_wait, char *out, size_t size,
                      uint64_t *seconds);

/* One worker of a contained stage (boot_stage_run_workers). */
struct boot_stage_work {
    const char *name;           /* "nvme", "net0 00:03.0": in its thread's name
                                 * ("boot: nvme"), the log and the report */
    const char *option;         /* its word in bootstage.stall=: "nvme", "net0" */
    void (*work)(void *argument);
    void *argument;             /* must outlive the call (static) */
    uint32_t deadline_ms;       /* 0: the stage's; never more than it */
};

/* Contained workers in one boot, every stage together. */
#define BOOT_STAGE_WORKERS_MAX 16
#define BOOT_STAGE_WORKER_NAME 16

/* A contained stage (the current one, once per boot): run each of the
 * `count` works in a worker thread of its own, all at once, and wait for
 * each until its deadline (counted from the stage's start). Returns how
 * many finished in time; `finished[i]` (if not NULL) says which. One that
 * did not finish is ABANDONED: the stage is recorded as failed ("did not
 * finish", naming it), and its worker goes on alone - so its argument
 * must outlive the call (static), and the caller must not read what its
 * work writes. The others' results are the caller's as usual. A work
 * with no thread to spare runs in the boot thread, after the others
 * started, without a time limit. At most BOOT_STAGE_WORKERS_MAX in a
 * boot (an internal limit: the kernel's steps stay under it). */
size_t boot_stage_run_workers(const struct boot_stage_work *works, size_t count,
                              bool *finished);

/* Does `argument` lie inside the stack [stack, stack + bytes)? (G3c) The
 * check boot_stage_run_workers asserts with the calling thread's own
 * kernel stack: an argument there - a local variable of the caller - is
 * gone, its bytes reused, while an abandoned worker still reads it. The
 * rule "must outlive the call" made a check. Pure, for the tests. */
bool boot_stage_on_stack(const void *argument, const void *stack, size_t bytes);

/* How long past its deadline a stage may run before it counts as hung. */
#define BOOT_STAGE_HANG_GRACE_MS 15000

/* The answer to a hung stage (see above): called once, from the
 * watchdog's thread, with the stage and the sentence that says what the
 * boot thread waits for. Set once, by the kernel, before the watchdog. */
typedef void (*boot_stage_hang_handler_t)(enum boot_stage stage, const char *why);
void boot_stage_on_hang(boot_stage_hang_handler_t handler);

/* From the watchdog, once a round, after boot_stage_watch: act on a hung
 * stage if this build does (see above). */
void boot_stage_watch_hang(uint64_t now_ms, const char *boot_thread_wait);

/* Was a hung stage acted on? (The boot thread, if it ever gets past it,
 * must not start the services: the rescue console has the machine.) */
bool boot_stage_hang_acted(void);

/* ---- the pure part, for the kernel tests -------------------------------- */

struct boot_stage_record {
    uint64_t start_tsc, end_tsc;        /* 0: not started / not ended */
    uint64_t start_ms;                  /* uptime at its start, once the timer ran */
    bool failed, late, overdue_reported, logged;
    bool abandoned;                     /* contained: a worker was left running */
    uint64_t waits_tsc;                 /* contained: its waits began (0: none) */
    bool recovered;                     /* hung, and the hang answer acted on it */
    char problem[96];
};

/* A contained worker, as the report sees it. Written under the stages'
 * lock (boot_stage.c); copied out with boot_stage_worker_get. */
struct boot_stage_worker_record {
    char name[BOOT_STAGE_WORKER_NAME];
    enum boot_stage stage;              /* BOOT_STAGES: a test's own worker */
    uint32_t deadline_ms;
    uint64_t start_tsc, end_tsc;        /* end: its work returned (0: not yet) */
    bool finished;                      /* its work returned */
    bool abandoned;                     /* the boot stopped waiting for it first */
};

enum boot_worker_outcome {
    BOOT_WORKER_RUNNING,                /* started; the boot still waits      */
    BOOT_WORKER_IN_TIME,                /* finished before its deadline       */
    BOOT_WORKER_ABANDONED,              /* left running; not finished (yet)   */
    BOOT_WORKER_FINISHED_LATE,          /* left running, then finished after all */
};
enum boot_worker_outcome boot_stage_worker_outcome(const struct boot_stage_worker_record *r);

/* A stage's outcome, from its record and its workers' (the report's). */
enum boot_stage_outcome {
    BOOT_STAGE_NOT_RUN,
    BOOT_STAGE_RUNNING,
    BOOT_STAGE_IN_TIME,
    BOOT_STAGE_OVERRAN,                 /* ended, past its deadline           */
    BOOT_STAGE_ABANDONED,               /* a worker left running, not finished */
    BOOT_STAGE_FINISHED_LATE,           /* every worker left running finished  */
    BOOT_STAGE_RECOVERY,                /* hung: the hang answer acted         */
};
enum boot_stage_outcome boot_stage_outcome_of(enum boot_stage stage,
                                              const struct boot_stage_record *r,
                                              uint64_t took_ms, bool workers_all_finished);

/* Milliseconds from the kernel's first instruction to `tsc` at `hz`. */
uint64_t boot_stage_tsc_to_ms(uint64_t origin_tsc, uint64_t tsc, uint64_t hz);

/* Is a stage that started at `start_ms` overdue at `now_ms`? */
bool boot_stage_overdue(enum boot_stage stage, uint64_t start_ms, uint64_t now_ms);

/* Has a stage that started at `start_ms` run past its deadline plus the
 * grace at `now_ms` (hung)? */
bool boot_stage_hung(enum boot_stage stage, uint64_t start_ms, uint64_t now_ms);

/* The hang answer's pure parts (K882), which boot_stage_watch_hang runs
 * on the live record under its lock. boot_stage_hang_mark: if `stage`,
 * started at r->start_ms, is hung at `now_ms` and *acted is still false,
 * mark the record (failed, recovered, problem "hung: <s> s"), set *acted
 * and *ran_ms, and return true - once only: with *acted set it changes
 * nothing and returns false. boot_stage_hang_why: the sentence the answer
 * is given. boot_stage_hang_choose: what kernel.c's answer does - a fatal
 * stage (or no stage) stops with the report, as does any stage before the
 * file system is up (`rescue_possible` false); else the rescue console. */
bool boot_stage_hang_mark(enum boot_stage stage, struct boot_stage_record *r,
                          uint64_t now_ms, bool *acted, uint64_t *ran_ms);
void boot_stage_hang_why(enum boot_stage stage, uint64_t ran_ms, const char *boot_thread_wait,
                         char *out, size_t size);
enum boot_stage_hang_choice {
    BOOT_HANG_STOP_FATAL,               /* panic: the kernel can't be trusted  */
    BOOT_HANG_STOP_TOO_EARLY,           /* panic: no file system for a console */
    BOOT_HANG_RESCUE,                   /* the rescue console, no services     */
};
enum boot_stage_hang_choice boot_stage_hang_choose(enum boot_stage stage, bool rescue_possible);

/* Did a stage that took `took_ms` end over its deadline? A contained
 * stage whose waits were cut at the deadline (`waits_cut`: a worker was
 * abandoned) stopped there by design and is judged by its own work before
 * the waits, `before_waits_ms`, only (K448). */
bool boot_stage_ended_late(enum boot_stage stage, uint64_t took_ms, bool waits_cut,
                           uint64_t before_waits_ms);

/* The log line for a stage's problem, with its class's answer said once:
 * "Boot stage: network had a problem - <problem>. The boot goes on (an
 * optional stage)". Returns what ksnprintf returns (empty for no stage). */
size_t boot_stage_problem_line(enum boot_stage stage, const char *problem, char *out,
                               size_t size);

/* A contained stage's problem when workers were left behind: what
 * happened only, "did not finish within its deadline of <ms> ms (<names>)";
 * the answer (the boot goes on) is boot_stage_problem_line's. */
void boot_stage_left_behind_problem(uint32_t longest_ms, const char *names, char *out,
                                    size_t size);

/* The stage `option` names in a bootstage.<what>=<option> word of
 * `cmdline`, or BOOT_STAGES. */
enum boot_stage boot_stage_from_option(const char *cmdline, const char *what);

/* The worker-and-wait part of boot_stage_run_workers, on runs the
 * caller owns (static: a worker that is not waited for keeps using its
 * run). Fill in work and argument (work NULL: nothing but the stall),
 * stall_ms, deadline_ms and record.name / record.stage; the rest is
 * set here. All of them start at once; each is waited for until its
 * deadline from that common start. Returns how many finished in time;
 * each one's record says which (finished, or abandoned). `done` is up
 * once more whenever a work finishes - also after it was abandoned. For
 * boot_stage.c and the tests. */
struct boot_stage_contained {
    void (*work)(void *argument);
    void *argument;
    uint32_t stall_ms;              /* bootstage.stall, applied in the worker */
    uint32_t deadline_ms;
    struct semaphore done;          /* up once the work has finished */
    struct boot_stage_worker_record record;     /* under the stages' lock */
};
size_t boot_stage_contain_all(struct boot_stage_contained *runs, size_t count);

/* The same, each deadline counted from `start_ms` (uptime) instead of
 * now: boot_stage_run_workers passes the stage's start. A start whose
 * deadline is already past waits not at all (only a finished run counts). */
size_t boot_stage_contain_from(struct boot_stage_contained *runs, size_t count,
                               uint64_t start_ms);

/* A worker whose thread can't be made (no RAM) is not run at all - never
 * in the caller's thread, where its deadline couldn't hold: its record
 * ends abandoned and never finished, and it is not waited for (outside
 * review of kernel.c, 1 January 2027). The tests make the next `n`
 * worker threads fail so (0: none). */
void boot_stage_test_refuse_threads(uint32_t n);

/* One run: the same, named `name`, with `deadline_ms`; true if it
 * finished in time. */
bool boot_stage_contain(struct boot_stage_contained *run, const char *name,
                        uint32_t deadline_ms);

/* A copy of a run's record, under the stages' lock (a worker may write
 * it at the same moment). */
void boot_stage_contained_record(const struct boot_stage_contained *run,
                                 struct boot_stage_worker_record *out);

/* The stage running now and its start (uptime ms), without a lock - for
 * the HPET NMI watchdog (drivers/sensors/hpet_nmi.c, K371), which may
 * run while any lock is held. False once the boot's stages are over, or
 * before the clock knows its rate. */
bool boot_stage_now(enum boot_stage *stage, uint64_t *start_ms);

/* Tests: a copy of a stage's record. */
void boot_stage_record_get(enum boot_stage stage, struct boot_stage_record *out);

/* The boot's contained workers so far, and a copy of worker `index`'s
 * record (false past the last). */
size_t boot_stage_worker_count(void);
bool boot_stage_worker_get(size_t index, struct boot_stage_worker_record *out);

/* SYS_HWINFO's HWINFO_BOOT_STAGES (abi/hwinfo.h): every stage and worker
 * of this boot, into `out` (zeroed by the caller; the header is the
 * caller's). The problem sentences only for root (else
 * HWINFO_FLAG_MASKED): like the log, they are the kernel's to tell. */
struct hwinfo_boot_stages;
void boot_stage_report(struct hwinfo_boot_stages *out, bool root);

#endif
