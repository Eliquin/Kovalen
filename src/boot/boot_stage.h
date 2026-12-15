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
 * device's start) run that work in a worker thread, and the boot thread
 * waits for it at most until the stage's deadline
 * (boot_stage_run_contained). A disk or network controller that never
 * answers then costs the boot its deadline, not the boot: the stage is
 * recorded as "did not finish", a warning says so, and the boot goes on.
 * The worker is left to finish, or not, on its own. If it finishes after
 * the DMA lockdown (security stage), its device has been blocked already:
 * the safe side - a late driver gets less, never more.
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
 * stalls in its worker. Every stage but "early" can be named (the options
 * are read inside it). A release build ignores them.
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

/* A contained stage (the current one): run `work(argument)` in a worker
 * thread and wait for it until the stage's deadline. True: it finished.
 * False: it did not, the stage is recorded as failed ("did not finish"),
 * and the worker goes on alone - so `argument` must outlive the call
 * (static), and the caller must not read what `work` writes. Without a
 * thread to spare it runs `work` here and returns true. */
bool boot_stage_run_contained(void (*work)(void *argument), void *argument);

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
    bool abandoned;                     /* contained: its worker was left running */
    char problem[96];
};

/* Milliseconds from the kernel's first instruction to `tsc` at `hz`. */
uint64_t boot_stage_tsc_to_ms(uint64_t origin_tsc, uint64_t tsc, uint64_t hz);

/* Is a stage that started at `start_ms` overdue at `now_ms`? */
bool boot_stage_overdue(enum boot_stage stage, uint64_t start_ms, uint64_t now_ms);

/* Has a stage that started at `start_ms` run past its deadline plus the
 * grace at `now_ms` (hung)? */
bool boot_stage_hung(enum boot_stage stage, uint64_t start_ms, uint64_t now_ms);

/* The stage `option` names in a bootstage.<what>=<option> word of
 * `cmdline`, or BOOT_STAGES. */
enum boot_stage boot_stage_from_option(const char *cmdline, const char *what);

/* The worker-and-wait part of boot_stage_run_contained, on a run the
 * caller owns (static: a worker that is not waited for keeps using it).
 * Fill in work and argument (stall_ms, used: 0); true if the work
 * finished within `deadline_ms`. Then `done` is up once more whenever it
 * finishes. For boot_stage.c and the tests. */
struct boot_stage_contained {
    void (*work)(void *argument);
    void *argument;
    uint32_t stall_ms;              /* bootstage.stall, applied in the worker */
    bool used;
    struct semaphore done;          /* up once the work has finished */
};
bool boot_stage_contain(struct boot_stage_contained *run, const char *name,
                        uint32_t deadline_ms);

/* The stage running now and its start (uptime ms), without a lock - for
 * the HPET NMI watchdog (drivers/sensors/hpet_nmi.c, K371), which may
 * run while any lock is held. False once the boot's stages are over, or
 * before the clock knows its rate. */
bool boot_stage_now(enum boot_stage *stage, uint64_t *start_ms);

/* Tests: a copy of a stage's record. */
void boot_stage_record_get(enum boot_stage stage, struct boot_stage_record *out);

#endif
