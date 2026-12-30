/*
 * watchdog.c - the kernel watchdog. See watchdog.h, abi/hwinfo.h.
 *
 * WHAT IT IS FOR
 * Some trouble leaves no crash, only a slower or stranger machine: a
 * processor that keeps throttling, memory that keeps correcting single
 * bit errors, a CPU stuck with preemption off, a thread that waits for
 * something that never comes, a device whose interrupt fires without
 * end, an SSD that says its spare blocks run out. This file looks for
 * each, once a second, and when it finds one it writes ONE line to the
 * kernel log (starting "Watchdog:"), counts it, and keeps it in a ring of
 * the last HWINFO_WD_EVENTS_MAX events, which crash reports print and
 * the System Monitor shows. It never acts: no panic, no reset, no kill.
 *
 * THE ONE RULE (as all of src/drivers/sensors/): ONLY READ. No MSR is
 * written - not even the sticky "it happened" log bits of the thermal
 * registers, or an MCA bank's STATUS, which the architecture lets
 * software clear: clearing is a write. So each finding is remembered
 * here instead, and reported once.
 *
 * THE CHECKS
 *
 *   Throttling      IA32_THERM_STATUS (0x19C, per core) and
 *                   IA32_PACKAGE_THERM_STATUS (0x1B1) have LIVE bits -
 *                   thermal throttling (0), PROCHOT# (2), critical
 *                   temperature (4), power limit (10) - and next to
 *                   each a sticky LOG bit (1, 3, 5, 11). Each CPU reads
 *                   its own core register in its tick, once a second
 *                   (only when CPUID says the register exists, the same
 *                   plan as cpu_sensors.c); the thread reads the
 *                   package one. A live bit that changes is an edge: one
 *                   event per kind of change, all CPUs that made the same
 *                   change together (a package-wide power limit flips
 *                   all twelve threads of the Legion at once), counted
 *                   once per CPU. A log bit that turns on while its live
 *                   bit was never seen on was a throttle shorter than a
 *                   second; log bits already on at the first look were
 *                   set before Kovalen (or earlier in this boot).
 *
 *   Machine checks  The CPU's error-reporting banks (MCA): IA32_MCG_CAP
 *                   (0x179) bits 7:0 say how many; bank i's STATUS is
 *                   MSR 0x401 + 4i. VAL (63) set and UC (61) clear is an
 *                   error the hardware CORRECTED (a flipped memory bit,
 *                   a cache error retried) - harmless once, a warning
 *                   sign when it keeps happening. Each CPU reads every
 *                   bank in its tick once a second (some banks belong to
 *                   a core, some to the package: each CPU sees its own);
 *                   a STATUS value not reported before for that bank is
 *                   reported and counted. VAL with UC set means an
 *                   uncorrected error was left there - normally from
 *                   before this boot, since a live one raises a machine
 *                   check exception: reported, not counted as corrected.
 *                   No CMCI (the corrected-error interrupt): polling is
 *                   enough for a counter, and needs nothing written.
 *
 *   Soft lockup     A CPU whose timer still ticks but that has not
 *                   switched threads for lockup_s seconds while a switch
 *                   was due - someone waited for the CPU (need_resched)
 *                   or preemption was off. Sampled by the CPU itself in
 *                   its tick (sched.c calls watchdog_tick), where reading
 *                   its own current thread is safe: the same thread with
 *                   the same CPU time charged (charged at every switch)
 *                   is "no switch". Counted in SAMPLES, not in clock
 *                   time, so a virtual CPU the host stopped for a while
 *                   is not mistaken for a stuck one. A CPU stuck with
 *                   interrupts off has no tick: that is a HARD lockup,
 *                   which this cannot see - the next check does.
 *
 *   Hard lockup     (K127) Each CPU, in its own sample, looks at its
 *                   BUDDY - the next online CPU - and its tick count. A
 *                   buddy whose count has not moved for hard_s seconds
 *                   (counted in the watcher's samples) has interrupts off
 *                   and is stuck. It is sent an NMI, which `cli` cannot
 *                   block; the NMI only notes where it was (watchdog_nmi:
 *                   no locks, nothing else - the stuck CPU may hold any
 *                   lock), and the watcher's next sample records it with
 *                   the function. Nothing is stopped: a report, not a
 *                   panic, so a false alarm costs a log line. The NMI is
 *                   an IPI through the local APIC, as for a panic's stop
 *                   - no new hardware is programmed. One CPU: no buddy.
 *
 *   Hung thread     A thread BLOCKED in an uninterruptible wait with no
 *                   deadline, on the same wait queue, without running,
 *                   for hung_s seconds (thread_wait_snapshot, once a
 *                   second). Kernel threads that sleep until there is
 *                   work wait exactly like that, forever and normally:
 *                   they say so themselves (wait_queue_wait_idle,
 *                   semaphore_down_idle - K126) and are left out.
 *
 *   Interrupt storm A source - an 8259 line or a message vector, from
 *                   irq_stats_snapshot() - above storm_per_s interrupts a
 *                   second between two rounds. Reported when it starts;
 *                   its end is a line in the log.
 *
 *   HPET NMI        (K371) What the HPET NMI watchdog (hpet_nmi.c) found
 *                   since the last round: a CPU or this very thread
 *                   that stopped - seen from an NMI, which needs neither.
 *                   An event of kind LOCKUP.
 *
 *   NVMe            The SMART critical_warning byte of each NVMe disk,
 *                   through nvme_describe() every nvme_period_s:
 *                   reported when it changes, and at the first look if
 *                   it is not 0. The round never waits for a disk
 *                   (K1049): nvme_describe copies the disk's last
 *                   reading and asks its health thread for a new one,
 *                   which the next look sees. A round that waited for a
 *                   stalled SSD (up to a minute, then a reset) stopped
 *                   the round count, and the HPET NMI watchdog reset a
 *                   release machine for it.
 *
 * COSTS
 * Every tick: one compare. Once a second per CPU: a few rdmsr (one
 * thermal register, the MCA banks: ten on the Legion). Once a second on
 * the thread: a walk over the blocked threads with interrupts off, the
 * interrupt table, one rdmsr. Every nvme_period_s: one health read per
 * disk, done by the disk's health thread.
 *
 * LOCKS
 * The ring is behind an interrupt-safe spinlock (the tick records
 * lockups into it). Writing to the kernel log is left to the thread: each
 * round logs the events recorded since the last one. A round runs under
 * round_lock (a mutex), so a test's watchdog_check_now() and the thread
 * never interleave.
 */
#include <stdarg.h>
#include "drivers/sensors/watchdog.h"
#include "boot/boot_stage.h"
#include "drivers/sensors/sensors.h"
#include "drivers/nvme.h"
#include "drivers/power/power_meter.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/irq_vector.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"
#include "lib/format.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/elf_symbols.h"
#include "arch/x86_64/lapic.h"
#include "drivers/sensors/hpet_nmi.h"
#include "drivers/sensors/tco.h"
#include "arch/x86_64/idt.h"

#define MSR_MCG_CAP                 0x179
#define MSR_MC0_STATUS              0x401   /* bank i: 0x401 + 4 * i      */
#define MSR_THERM_STATUS            0x19C
#define MSR_PACKAGE_THERM_STATUS    0x1B1

#define MCI_STATUS_VAL              (1ull << 63)
#define MCI_STATUS_OVER             (1ull << 62)
#define MCI_STATUS_UC               (1ull << 61)

/* The thermal registers' live bits and, one higher each, their logs. */
#define THERM_LIVE_THERMAL          (1ull << 0)
#define THERM_LIVE_PROCHOT          (1ull << 2)
#define THERM_LIVE_CRITICAL         (1ull << 4)
#define THERM_LIVE_POWER            (1ull << 10)
#define THERM_LIVE_MASK  (THERM_LIVE_THERMAL | THERM_LIVE_PROCHOT | THERM_LIVE_CRITICAL | \
                          THERM_LIVE_POWER)
#define THERM_LOG_MASK              (THERM_LIVE_MASK << 1)

/* ------------------------------------------------------- the one table -- */

static struct watchdog_limits limits = {
    .period_ms     = 1000,      /* one round a second: "at most 1 Hz"       */
    .lockup_s      = 20,        /* as Linux's soft lockup (2 x 10 s)        */
    .hard_s        = 10,        /* as Linux's hard lockup detector          */
    .hung_s        = 120,       /* as Linux's hung task detector            */
    .storm_per_s   = 100000,    /* a busy NVMe SSD stays below; a stuck
                                   level-triggered line goes far above      */
    .nvme_period_s = 60,        /* a health read is two admin commands (on
                                   the disk's own thread, nvme.c): warnings
                                   change rarely                            */
    .log_per_min   = 10,        /* per kind; the rest is counted, and one
                                   "N not logged" event says so             */
};

/* Waits where a kernel thread sleeps until there is work - forever, if
 * there is none. Uninterruptible and without a deadline, so they look
 * like hung threads; they are not (see "Hung thread" above, K126). */

/* --------------------------------------------------------------- state -- */

static bool started;
static bool thread_running;             /* the watchdog thread exists (K371) */
static struct mutex round_lock = MUTEX_INIT(round_lock, "watchdog round");

/* The ring and the counts: under ring_lock (interrupt-safe). */
static struct spinlock ring_lock = SPINLOCK_INIT("watchdog ring");
static struct hwinfo_wd_event ring_slots[HWINFO_WD_EVENTS_MAX];
static struct wd_ring ring = { ring_slots, HWINFO_WD_EVENTS_MAX, 1 };
static uint64_t total_events;
static uint64_t counts[HWINFO_WD_KINDS];
static uint64_t mca_corrected[HWINFO_WD_BANKS_MAX];
static struct {
    uint64_t window_ms;         /* when this minute began                   */
    uint32_t logged;            /* events put in the ring in it             */
    uint64_t suppressed;        /* and those that were not                  */
} rate[HWINFO_WD_KINDS];
static uint64_t logged_seq;     /* the round has logged events up to this   */

/* What the checks found possible (HWINFO_WD_ACTIVE bits), and the machine. */
static uint32_t active;
static uint64_t rounds;
static uint64_t sensor_plan;    /* cpu_sensors_plan for this processor      */
static uint32_t mca_banks;
static uint32_t throttle_now;   /* CPUs with a live bit on, last round       */

/* Each CPU's own sample, written in its tick. */
struct cpu_watch {
    uint64_t next_ns;           /* its next sample                          */
    /* Hard lockup: its own tick count, and its look at its buddy. */
    volatile uint64_t beats;
    uint32_t buddy;                         /* + 1; 0 none yet             */
    uint64_t buddy_beats;
    uint32_t buddy_still;                   /* samples without a beat      */
    bool     buddy_nmi_sent, buddy_reported;
    /* Set by a watcher before its NMI, answered by watchdog_nmi. */
    volatile bool     nmi_asked, nmi_answered;
    volatile uint64_t nmi_rip;
    /* Soft lockup. */
    const void *last_thread;
    uint64_t last_cpu_ns;
    uint32_t stuck_samples;
    bool     reported;
    /* Its thermal register and MCA banks, as last read. */
    volatile bool     therm_valid;
    volatile uint64_t therm;
    volatile uint32_t mca_valid;            /* bit = bank read             */
    volatile uint64_t mca[HWINFO_WD_BANKS_MAX];
};
static struct cpu_watch watch[MAX_CPUS];

/* The thread's memory of what it has seen (round_lock). */
static struct {
    bool     seen;
    uint64_t live, log;
} therm_seen[MAX_CPUS], package_seen;

#define MCA_REMEMBERED 4
static uint64_t mca_reported[HWINFO_WD_BANKS_MAX][MCA_REMEMBERED];
static uint32_t mca_reported_next[HWINFO_WD_BANKS_MAX];

#define WAITS_MAX 256
/* The snapshot buffers are static, not on the heap: the watchdog must not
 * change the heap's layout for everything after it (the kernel tests
 * compare free pages around their work). */
static struct thread_wait_info waits[WAITS_MAX];
static struct {
    uint64_t id;
    uintptr_t queue;
    uint64_t cpu_ns;
    uint64_t since_ms;
    bool     reported;
    bool     present;                           /* seen this round          */
} waiting[WAITS_MAX];
static uint32_t waiting_count;

#define SOURCES_MAX 96
static struct irq_stat sources[SOURCES_MAX];
static struct {
    uint64_t count;
    uint32_t name_hash;         /* a different owner: start again           */
    bool     known;
    bool     storming;
} vector_seen[256];
static uint64_t sources_ms;     /* when the counts above were taken         */

#define NVME_MAX 8
static int16_t nvme_warning[NVME_MAX];          /* -1: not read yet         */
static uint64_t nvme_next_ms;
static bool nvme_follow_up;                     /* the next look is the short one */
#define NVME_FOLLOW_UP_MS 2000                  /* after asking for new readings  */
static uint32_t nvme_disks;

/* ---------------------------------------------------------------- ring -- */

void wd_ring_init(struct wd_ring *r, struct hwinfo_wd_event *slots, uint32_t size)
{
    r->slots = slots;
    r->size = size;
    r->next_seq = 1;
    memset(slots, 0, sizeof *slots * size);
}

uint64_t wd_ring_push(struct wd_ring *r, const struct hwinfo_wd_event *e)
{
    uint64_t seq = r->next_seq++;
    struct hwinfo_wd_event *slot = &r->slots[(seq - 1) % r->size];
    *slot = *e;
    slot->seq = seq;
    slot->text[sizeof slot->text - 1] = '\0';
    return seq;
}

uint32_t wd_ring_copy(const struct wd_ring *r, struct hwinfo_wd_event *out, uint32_t max)
{
    uint64_t stored = r->next_seq - 1;
    uint64_t have = stored < r->size ? stored : r->size;
    if (have > max)
        have = max;                     /* the newest `max` of them         */
    uint64_t first = r->next_seq - have;
    for (uint64_t i = 0; i < have; i++)
        out[i] = r->slots[(first + i - 1) % r->size];
    return (uint32_t)have;
}

/* ------------------------------------------------------------- events -- */

/* Record one finding: `count` occurrences counted, one event stored
 * (unless this kind has had log_per_min already this minute). Interrupt
 * safe; logging happens in the next round. */
static void record(uint32_t kind, uint32_t cpu, uint64_t value, uint64_t count,
                   const char *format, ...) KPRINTF_FORMAT(5, 6);

static void push_locked(uint32_t kind, uint32_t cpu, uint64_t value, uint64_t now_ms,
                        const char *text)
{
    struct hwinfo_wd_event e;
    memset(&e, 0, sizeof e);
    e.uptime_ms = now_ms;
    e.kind = kind;
    e.cpu = cpu;
    e.value = value;
    strlcpy(e.text, text, sizeof e.text);
    wd_ring_push(&ring, &e);
}

/* A new minute for `kind`: say how many were not logged in the last. */
static void roll_window_locked(uint32_t kind, uint64_t now_ms)
{
    if (now_ms - rate[kind].window_ms < 60000 && rate[kind].window_ms != 0)
        return;
    if (rate[kind].suppressed > 0) {
        static const char *const names[HWINFO_WD_KINDS] = {
            "", "throttle", "machine-check", "lockup", "hung-thread", "storm", "NVMe", "",
        };
        char text[96];
        ksnprintf(text, sizeof text, "%lu more %s event(s) in a minute, counted but not logged",
                  rate[kind].suppressed, names[kind]);
        counts[HWINFO_WD_SUPPRESSED] += rate[kind].suppressed;
        push_locked(HWINFO_WD_SUPPRESSED, HWINFO_WD_NO_CPU, rate[kind].suppressed, now_ms,
                    text);
        total_events++;
    }
    rate[kind].window_ms = now_ms ? now_ms : 1;
    rate[kind].logged = 0;
    rate[kind].suppressed = 0;
}

static void record(uint32_t kind, uint32_t cpu, uint64_t value, uint64_t count,
                   const char *format, ...)
{
    char text[96];
    va_list args;
    va_start(args, format);
    kvsnprintf(text, sizeof text, format, args);
    va_end(args);
    uint64_t now_ms = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&ring_lock);
    counts[kind] += count;
    roll_window_locked(kind, now_ms);
    if (rate[kind].logged < limits.log_per_min) {
        rate[kind].logged++;
        push_locked(kind, cpu, value, now_ms, text);
        total_events++;
    } else {
        rate[kind].suppressed++;
    }
    spin_unlock_irqrestore(&ring_lock, flags);
}

/* Write the events recorded since the last round to the kernel log. */
static void log_new_events(void)
{
    static struct hwinfo_wd_event copy[HWINFO_WD_EVENTS_MAX];   /* round_lock */
    uint64_t flags = spin_lock_irqsave(&ring_lock);
    uint64_t now_ms = timer_uptime_ms();
    for (uint32_t k = 1; k < HWINFO_WD_SUPPRESSED; k++)
        if (rate[k].suppressed > 0)
            roll_window_locked(k, now_ms);
    uint32_t n = wd_ring_copy(&ring, copy, HWINFO_WD_EVENTS_MAX);
    uint64_t newest = ring.next_seq - 1;
    uint64_t from = logged_seq;
    logged_seq = newest;
    spin_unlock_irqrestore(&ring_lock, flags);

    if (n > 0 && copy[0].seq > from + 1)
        klog_warn("Watchdog: %lu event(s) came too fast to be logged (see the counts)",
                  copy[0].seq - from - 1);
    for (uint32_t i = 0; i < n; i++) {
        if (copy[i].seq <= from)
            continue;
        if (copy[i].kind == HWINFO_WD_THROTTLE || copy[i].kind == HWINFO_WD_SUPPRESSED)
            klog_info("Watchdog: %s", copy[i].text);
        else
            klog_warn("Watchdog: %s", copy[i].text);
    }
}

/* ------------------------------------------------- each CPU, in its tick -- */

static void sample_lockup(struct cpu_watch *w, uint32_t index)
{
    struct cpu *c = this_cpu();
    struct thread *t = c->current;
    if (t == NULL || t == c->idle || t != w->last_thread || t->cpu_ns != w->last_cpu_ns) {
        w->last_thread = t;
        w->last_cpu_ns = t != NULL ? t->cpu_ns : 0;
        w->stuck_samples = 0;
        w->reported = false;
        return;
    }
    /* The same thread, not switched out since the last sample. Was a
     * switch due all along? Someone waits for this CPU, or preemption is
     * off. Otherwise it simply has the CPU to itself. */
    bool due = c->need_resched || c->preempt_count > 0;
    if (!due) {
        w->stuck_samples = 0;
        return;
    }
    w->stuck_samples++;
    uint64_t seconds = (uint64_t)w->stuck_samples * limits.period_ms / 1000;
    if (!w->reported && seconds >= limits.lockup_s) {
        w->reported = true;
        record(HWINFO_WD_LOCKUP, index, seconds, 1,
               "soft lockup: cpu%u ran '%s' for %lus without a switch (%s)", index, t->name,
               seconds, c->preempt_count > 0 ? "preemption off" : "others waiting");
    }
}

/* The next ticking CPU after `index` (wrapping), or -1. The boot CPU
 * never sets `online` (only the others do, in smp.c), but always ticks. */
static int32_t buddy_of(uint32_t index)
{
    for (uint32_t k = 1; k < MAX_CPUS; k++) {
        uint32_t j = (index + k) % MAX_CPUS;
        struct cpu *c = cpu_at(j);
        if (c != NULL && (j == 0 || c->online))     /* CPU 0: the boot CPU */
            return j == index ? -1 : (int32_t)j;
    }
    return -1;
}

static void sample_hard_lockup(struct cpu_watch *w, uint32_t index)
{
    int32_t b = buddy_of(index);
    if (b < 0 || limits.hard_s == 0)
        return;
    struct cpu_watch *bw = &watch[b];
    uint64_t beats = bw->beats;
    if (w->buddy != (uint32_t)b + 1 || beats != w->buddy_beats) {
        w->buddy = (uint32_t)b + 1;
        w->buddy_beats = beats;
        w->buddy_still = 0;
        w->buddy_nmi_sent = w->buddy_reported = false;
        return;
    }
    w->buddy_still++;
    uint64_t seconds = (uint64_t)w->buddy_still * limits.period_ms / 1000;
    if (seconds < limits.hard_s || w->buddy_reported)
        return;
    if (!w->buddy_nmi_sent) {
        /* Where is it? The answer comes in the next sample. */
        w->buddy_nmi_sent = true;
        bw->nmi_answered = false;
        __atomic_store_n(&bw->nmi_asked, true, __ATOMIC_RELEASE);
        lapic_send_nmi(cpu_at((uint32_t)b)->apic_id);
        return;
    }
    w->buddy_reported = true;
    if (!__atomic_load_n(&bw->nmi_answered, __ATOMIC_ACQUIRE)) {
        record(HWINFO_WD_LOCKUP, (uint32_t)b, seconds, 1,
               "hard lockup: cpu%d has not ticked for %lus and does not answer an NMI",
               b, seconds);
        return;
    }
    uint64_t rip = bw->nmi_rip;
    struct elf_symbol sym;
    char where[64];
    if (kernel_symbol_lookup(rip, &sym))
        ksnprintf(where, sizeof where, "%.*s+%#lx", (int)(sym.name_length < 40 ? sym.name_length : 40),
                  sym.name, sym.offset);
    else
        ksnprintf(where, sizeof where, "%#lx", rip);
    record(HWINFO_WD_LOCKUP, (uint32_t)b, seconds, 1,
           "hard lockup: cpu%d has not ticked for %lus (interrupts off), at %s", b, seconds,
           where);
}

bool watchdog_nmi(uint64_t rip)
{
    /* Which CPU are we? By the local APIC, not GS: an NMI can come at
     * any instruction, even between the two halves of a swapgs. */
    uint32_t id = lapic_id();
    bool asked = false;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        struct cpu *c = cpu_at(i);
        if (c == NULL || c->apic_id != id)
            continue;
        struct cpu_watch *w = &watch[i];
        if (__atomic_exchange_n(&w->nmi_asked, false, __ATOMIC_ACQ_REL)) {
            w->nmi_rip = rip;
            __atomic_store_n(&w->nmi_answered, true, __ATOMIC_RELEASE);
            asked = true;
        }
        break;
    }
    /* The HPET's NMI (K371) too - always asked: two NMIs that come
     * together are delivered as one, and the HPET's comparator is
     * re-armed only by its handler. */
    bool hpet = hpet_nmi_handle(rip);
    return asked || hpet;
}

uint64_t watchdog_cpu_beats(uint32_t index)
{
    return index < MAX_CPUS ? watch[index].beats : 0;
}

uint64_t watchdog_rounds(void)
{
    return __atomic_load_n(&rounds, __ATOMIC_RELAXED);
}

bool watchdog_running(void)
{
    return __atomic_load_n(&thread_running, __ATOMIC_ACQUIRE);
}

/* NMIs let go unclaimed (idt.c): said when new ones came. */
static void check_unclaimed_nmis(void)
{
    static uint64_t seen;
    uint64_t now = idt_unclaimed_nmis();
    if (now != seen) {
        klog_warn("Watchdog: %lu NMI(s) nobody claimed since the last look (%lu in all); "
                  "let go - no bus or memory error was flagged", now - seen, now);
        seen = now;
    }
}

/* What the HPET NMI watchdog found since the last round (K371): an event
 * (round_lock held). */
static void check_hpet_nmi(void)
{
    struct hpet_nmi_finding f;
    if (!hpet_nmi_take_finding(&f))
        return;
    struct elf_symbol sym;
    char where[64];
    if (kernel_symbol_lookup(f.rip, &sym))
        ksnprintf(where, sizeof where, "%.*s+%#lx",
                  (int)(sym.name_length < 40 ? sym.name_length : 40), sym.name, sym.offset);
    else
        ksnprintf(where, sizeof where, "%#lx", f.rip);
    if (f.kind == HPET_NMI_FOUND_CPU)
        record(HWINFO_WD_LOCKUP, f.cpu, f.seconds, 1,
               "HPET NMI: cpu%u has not ticked for %lus (cpu0 was at %s)", f.cpu, f.seconds,
               where);
    else
        record(HWINFO_WD_LOCKUP, HWINFO_WD_NO_CPU, f.seconds, 1,
               "HPET NMI: the watchdog thread did not run for %lus%s (cpu0 was at %s)",
               f.seconds, f.kind == HPET_NMI_FOUND_BOOT ? ", the boot stage hung" : "", where);
}

void watchdog_tick(uint64_t now_ns)
{
    if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE))
        return;
    uint32_t index = this_cpu_index();
    if (index >= MAX_CPUS)
        return;
    struct cpu_watch *w = &watch[index];
    w->beats++;                         /* the buddy's sign of life */
    if (__builtin_expect(now_ns < w->next_ns, 1))
        return;
    w->next_ns = now_ns + (uint64_t)limits.period_ms * 1000000ull;

    sample_lockup(w, index);
    sample_hard_lockup(w, index);
    uint64_t value;
    if ((sensor_plan & HWINFO_MSR_THERM_STATUS) &&
        msr_read_safe(MSR_THERM_STATUS, &value) == 0) {
        w->therm = value;
        w->therm_valid = true;
    }
    uint32_t valid = 0;
    for (uint32_t bank = 0; bank < mca_banks; bank++)
        if (msr_read_safe(MSR_MC0_STATUS + 4 * bank, &value) == 0) {
            w->mca[bank] = value;
            valid |= 1u << bank;
        }
    w->mca_valid = valid;
}

/* --------------------------------------------------------- throttling -- */

/* "thermal+power-limit", or "none". */
static void therm_words(uint64_t bits, char *out, size_t size)
{
    static const struct { uint64_t bit; const char *word; } words[] = {
        { THERM_LIVE_THERMAL, "thermal" }, { THERM_LIVE_PROCHOT, "PROCHOT" },
        { THERM_LIVE_CRITICAL, "critical-temperature" }, { THERM_LIVE_POWER, "power-limit" },
    };
    size_t used = 0;
    out[0] = '\0';
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++)
        if (bits & words[i].bit)
            used += ksnprintf(out + used, size - used, "%s%s", used ? "+" : "", words[i].word);
    if (used == 0)
        strlcpy(out, "none", size);
}

/* One group of CPUs that made the same change. */
struct therm_change {
    uint64_t from, to;          /* live bits                               */
    uint64_t cpus;              /* mask                                    */
    uint32_t first, count;
};

static void report_therm_group(const struct therm_change *g, const char *what)
{
    char from[64], to[64];
    therm_words(g->from, from, sizeof from);
    therm_words(g->to, to, sizeof to);
    if (g->count == 1)
        record(HWINFO_WD_THROTTLE, g->first, g->to, 1, "throttle %s: cpu%u %s (was %s)", what,
               g->first, to, from);
    else
        record(HWINFO_WD_THROTTLE, HWINFO_WD_NO_CPU, g->to, g->count,
               "throttle %s: %u CPUs (mask %#lx) %s (was %s)", what, g->count, g->cpus, to, from);
}

static void add_change(struct therm_change *groups, uint32_t *n, uint32_t max, uint64_t from,
                       uint64_t to, uint32_t cpu)
{
    for (uint32_t i = 0; i < *n; i++)
        if (groups[i].from == from && groups[i].to == to) {
            groups[i].cpus |= 1ull << cpu;
            groups[i].count++;
            return;
        }
    if (*n == max)
        return;
    groups[(*n)++] = (struct therm_change){ from, to, 1ull << cpu, cpu, 1 };
}

static void check_throttle(void)
{
    if (!(active & HWINFO_WD_ACTIVE(HWINFO_WD_THROTTLE)))
        return;
    struct therm_change edges[8], logs[8], start[8];
    uint32_t edge_count = 0, log_count = 0, start_count = 0, on = 0;
    uint64_t online = smp_active() ? smp_online_cpus() : 1ull << this_cpu_index();
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        if (!(online & (1ull << i)) || !watch[i].therm_valid)
            continue;
        uint64_t v = watch[i].therm;
        uint64_t live = v & THERM_LIVE_MASK, log = v & THERM_LOG_MASK;
        if (live)
            on++;
        if (!therm_seen[i].seen) {
            therm_seen[i].seen = true;
            therm_seen[i].live = live;
            therm_seen[i].log = log;
            if (live || log)
                add_change(start, &start_count, 8, 0, live | (log >> 1), i);
            continue;
        }
        if (live != therm_seen[i].live)
            add_change(edges, &edge_count, 8, therm_seen[i].live, live, i);
        /* A log bit that came on although its live bit was never seen on
         * (now or last time): a throttle shorter than one look. */
        uint64_t new_log = (log & ~therm_seen[i].log) >> 1;
        new_log &= ~(live | therm_seen[i].live);
        if (new_log)
            add_change(logs, &log_count, 8, 0, new_log, i);
        therm_seen[i].live = live;
        therm_seen[i].log = log;
    }
    throttle_now = on;
    for (uint32_t i = 0; i < start_count; i++) {
        char to[64];
        therm_words(start[i].to, to, sizeof to);
        record(HWINFO_WD_THROTTLE, start[i].count == 1 ? start[i].first : HWINFO_WD_NO_CPU,
               start[i].to, 0, "throttle at the first look: %u CPU(s) (mask %#lx) %s, "
               "now or before", start[i].count, start[i].cpus, to);
    }
    for (uint32_t i = 0; i < edge_count; i++)
        report_therm_group(&edges[i], "change");
    for (uint32_t i = 0; i < log_count; i++)
        report_therm_group(&logs[i], "between looks");

    uint64_t v;
    if ((sensor_plan & HWINFO_MSR_PKG_THERM) && msr_read_safe(MSR_PACKAGE_THERM_STATUS, &v) == 0) {
        uint64_t live = v & THERM_LIVE_MASK, log = v & THERM_LOG_MASK;
        char a[64], b[64];
        if (!package_seen.seen) {
            if (live || log) {
                therm_words(live | (log >> 1), a, sizeof a);
                record(HWINFO_WD_THROTTLE, HWINFO_WD_NO_CPU, live, 0,
                       "package throttle at the first look: %s, now or before", a);
            }
        } else {
            if (live != package_seen.live) {
                therm_words(live, a, sizeof a);
                therm_words(package_seen.live, b, sizeof b);
                record(HWINFO_WD_THROTTLE, HWINFO_WD_NO_CPU, live, 1,
                       "package throttle change: %s (was %s)", a, b);
            }
            uint64_t new_log = ((log & ~package_seen.log) >> 1) & ~(live | package_seen.live);
            if (new_log) {
                therm_words(new_log, a, sizeof a);
                record(HWINFO_WD_THROTTLE, HWINFO_WD_NO_CPU, new_log, 1,
                       "package throttle between looks: %s", a);
            }
        }
        package_seen.seen = true;
        package_seen.live = live;
        package_seen.log = log;
    }
}

/* ------------------------------------------------------ machine checks -- */

static bool mca_known(uint32_t bank, uint64_t status)
{
    for (uint32_t i = 0; i < MCA_REMEMBERED; i++)
        if (mca_reported[bank][i] == status)
            return true;
    return false;
}

static void check_mca(void)
{
    if (mca_banks == 0)
        return;
    uint64_t online = smp_active() ? smp_online_cpus() : 1ull << this_cpu_index();
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        if (!(online & (1ull << i)))
            continue;
        uint32_t valid = watch[i].mca_valid;
        for (uint32_t bank = 0; bank < mca_banks; bank++) {
            if (!(valid & (1u << bank)))
                continue;
            uint64_t status = watch[i].mca[bank];
            if (!(status & MCI_STATUS_VAL) || mca_known(bank, status))
                continue;
            mca_reported[bank][mca_reported_next[bank]++ % MCA_REMEMBERED] = status;
            bool corrected = !(status & MCI_STATUS_UC);
            const char *when = rounds == 0 ? ", found at the first look" : "";
            if (corrected) {
                uint64_t flags = spin_lock_irqsave(&ring_lock);
                mca_corrected[bank]++;
                spin_unlock_irqrestore(&ring_lock, flags);
                record(HWINFO_WD_MCE, i, status, 1,
                       "corrected machine-check error: bank %u, cpu%u, status %#lx, code %#lx%s%s",
                       bank, i, status, status & 0xFFFF,
                       status & MCI_STATUS_OVER ? ", overflow" : "", when);
            } else {
                record(HWINFO_WD_MCE, i, status, 1,
                       "UNCORRECTED machine-check error left in bank %u, cpu%u, status %#lx%s "
                       "(before this boot?)", bank, i, status, when);
            }
        }
    }
}

/* -------------------------------------------------------- hung threads -- */

static size_t waits_count;             /* round_lock: waits[] filled */

static void check_hung(uint64_t now_ms)
{
    size_t n = thread_wait_snapshot(waits, WAITS_MAX);
    waits_count = n < WAITS_MAX ? n : WAITS_MAX;
    for (uint32_t j = 0; j < waiting_count; j++)
        waiting[j].present = false;
    for (size_t i = 0; i < n; i++) {
        const struct thread_wait_info *t = &waits[i];
        if (t->interruptible != 0 || t->has_deadline || t->queue == 0 || t->idle)
            continue;
        uint32_t j = 0;
        while (j < waiting_count && waiting[j].id != t->id)
            j++;
        if (j == waiting_count) {
            if (waiting_count == WAITS_MAX)
                continue;
            waiting_count++;
            waiting[j].id = t->id;
            waiting[j].queue = 0;
        }
        waiting[j].present = true;
        if (waiting[j].queue != t->queue || waiting[j].cpu_ns != t->cpu_ns) {
            waiting[j].queue = t->queue;            /* a new wait          */
            waiting[j].cpu_ns = t->cpu_ns;
            waiting[j].since_ms = now_ms;
            waiting[j].reported = false;
            continue;
        }
        uint64_t seconds = (now_ms - waiting[j].since_ms) / 1000;
        if (!waiting[j].reported && seconds >= limits.hung_s) {
            waiting[j].reported = true;
            record(HWINFO_WD_HUNG, HWINFO_WD_NO_CPU, seconds, 1,
                   "hung thread: '%s' (id %lu, %s) waits for '%s' for %lus, uninterruptibly",
                   t->name, t->id, t->kernel ? "kernel" : "program",
                   t->wait[0] ? t->wait : "?", seconds);
        }
    }
    /* Forget threads that are no longer waiting. */
    uint32_t kept = 0;
    for (uint32_t j = 0; j < waiting_count; j++)
        if (waiting[j].present)
            waiting[kept++] = waiting[j];
    waiting_count = kept;
}

/* ---------------------------------------------------- the boot's stages -- */

/* A boot stage past its deadline (boot/boot_stage.h): reported once, with
 * what the boot thread ("main") waits for. Uses check_hung's snapshot. */
static void check_boot_stage(uint64_t now_ms)
{
    const char *wait = NULL;                    /* not blocked: it runs */
    char quoted[40];
    for (size_t i = 0; i < waits_count; i++)
        if (waits[i].kernel && strcmp(waits[i].name, "main") == 0) {
            if (waits[i].wait[0] != '\0') {
                ksnprintf(quoted, sizeof quoted, "'%s'", waits[i].wait);
                wait = quoted;
            } else {
                wait = waits[i].has_deadline ? "a timer (asleep)" : "something unnamed";
            }
            break;
        }
    char text[sizeof ((struct hwinfo_wd_event *)0)->text];
    uint64_t seconds;
    if (boot_stage_watch(now_ms, wait, text, sizeof text, &seconds))
        record(HWINFO_WD_HUNG, HWINFO_WD_NO_CPU, seconds, 1, "%s", text);
    /* Past the grace too: a release acts on it (boot_stage.h). */
    boot_stage_watch_hang(now_ms, wait);
}

/* ----------------------------------------------------- interrupt storms -- */

static uint32_t name_hash(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

static void check_storms(uint64_t now_ms)
{
    size_t total = irq_stats_snapshot(sources, SOURCES_MAX);
    size_t n = total < SOURCES_MAX ? total : SOURCES_MAX;
    uint64_t elapsed = now_ms - sources_ms;
    bool first = sources_ms == 0;
    sources_ms = now_ms;
    for (size_t i = 0; i < n; i++) {
        const struct irq_stat *s = &sources[i];
        uint32_t h = name_hash(s->name);
        typeof(&vector_seen[0]) v = &vector_seen[s->vector];
        if (!v->known || v->name_hash != h || s->count < v->count || first || elapsed == 0) {
            v->known = true;
            v->name_hash = h;
            v->count = s->count;
            v->storming = false;
            continue;
        }
        uint64_t rate_per_s = (s->count - v->count) * 1000 / elapsed;
        v->count = s->count;
        if (!v->storming && rate_per_s > limits.storm_per_s) {
            v->storming = true;
            record(HWINFO_WD_STORM, s->cpu, rate_per_s, 1,
                   "interrupt storm: '%s' (vector %u, cpu%u) %lu a second, over %u", s->name,
                   s->vector, s->cpu, rate_per_s, limits.storm_per_s);
        } else if (v->storming && rate_per_s <= limits.storm_per_s / 2) {
            v->storming = false;
            klog_info("Watchdog: the interrupt storm of '%s' (vector %u) ended: %lu a second",
                      s->name, s->vector, rate_per_s);
        }
    }
}

/* ---------------------------------------------------------------- NVMe -- */

static void check_nvme(uint64_t now_ms)
{
    if (now_ms < nvme_next_ms)
        return;
    /* Until a disk is there (the watchdog starts before the drivers),
     * look again in a few seconds, not a whole period later. */
    nvme_next_ms = now_ms + (nvme_disks > 0 ? (uint64_t)limits.nvme_period_s * 1000 : 5000);
    /* Static (round_lock): too big for the stack, and nothing on the
     * heap - the kernel tests count live allocations. */
    static struct hwinfo_nvme answer;
    struct hwinfo_nvme *n = &answer;
    uint32_t disks = 0;
    bool stale = false;
    for (uint32_t i = 0; i < NVME_MAX; i++) {
        memset(n, 0, sizeof *n);
        /* Never waits (0): see "NVMe" at the top. */
        if (nvme_describe(i, n, 0) < 0)
            break;
        disks++;
        if (n->health_ms == 0 || n->health_ms + NVME_FOLLOW_UP_MS < now_ms)
            stale = true;
        if (!(n->flags & HWINFO_NVME_HEALTH))
            continue;
        int16_t now = n->critical_warning;
        int16_t before = nvme_warning[i];
        nvme_warning[i] = now;
        if (now == before || (before < 0 && now == 0))
            continue;
        char words[64] = "";
        size_t used = 0;
        static const char *const bits[] = { "spare-low", "temperature", "reliability",
                                            "read-only", "backup-failed", "PMR" };
        for (int b = 0; b < 6; b++)
            if (now & (1 << b))
                used += ksnprintf(words + used, sizeof words - used, "%s%s", used ? "+" : "",
                                  bits[b]);
        record(HWINFO_WD_NVME, HWINFO_WD_NO_CPU, (uint64_t)now, 1,
               "NVMe disk %u (%s): critical warning %#x%s%s%s", i, n->model, now,
               used ? " " : "", words, before < 0 ? " at the first look" : "");
    }
    nvme_disks = disks;
    /* A copy older than this look asked for a new reading: look once
     * more shortly, to see it (not a whole period late). Once - a disk
     * that pauses its health (nvme.c) is not looked at every 2 s. */
    if (stale && !nvme_follow_up) {
        nvme_follow_up = true;
        nvme_next_ms = now_ms + NVME_FOLLOW_UP_MS;
    } else {
        nvme_follow_up = false;
    }
    if (disks > 0)
        __atomic_or_fetch(&active, HWINFO_WD_ACTIVE(HWINFO_WD_NVME), __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------- a round -- */

static void round_locked(void)
{
    uint64_t now_ms = timer_uptime_ms();
    check_throttle();
    check_mca();
    check_hung(now_ms);
    check_boot_stage(now_ms);
    check_storms(now_ms);
    check_nvme(now_ms);
    check_hpet_nmi();
    check_unclaimed_nmis();
    __atomic_add_fetch(&rounds, 1, __ATOMIC_RELAXED);
    log_new_events();
}

void watchdog_check_now(void)
{
    if (!__atomic_load_n(&started, __ATOMIC_ACQUIRE))
        return;
    mutex_lock(&round_lock);
    round_locked();
    mutex_unlock(&round_lock);
}

static int watchdog_main(void *argument)
{
    (void)argument;
    for (;;) {
        thread_sleep_ms(limits.period_ms);
        watchdog_check_now();
        /* The power kit's meters and per-program estimate ride on this
         * once-a-second wake-up instead of one of their own. */
        power_meter_poll(true);
    }
    return 0;
}

void watchdog_start(void)
{
    if (started)
        return;
    sensor_plan = cpu_sensors_current_plan();
    if (sensor_plan & (HWINFO_MSR_THERM_STATUS | HWINFO_MSR_PKG_THERM))
        active |= HWINFO_WD_ACTIVE(HWINFO_WD_THROTTLE);
    /* Machine-check banks: CPUID 1 EDX bit 7 (MCE) and 14 (MCA). */
    uint32_t a, b, c, d;
    cpuid(0, &a, &b, &c, &d);
    if (a >= 1) {
        cpuid(1, &a, &b, &c, &d);
        uint64_t cap;
        if ((d & (1u << 7)) && (d & (1u << 14)) && msr_read_safe(MSR_MCG_CAP, &cap) == 0) {
            mca_banks = (uint32_t)(cap & 0xFF);
            if (mca_banks > HWINFO_WD_BANKS_MAX)
                mca_banks = HWINFO_WD_BANKS_MAX;
        }
    }
    if (mca_banks > 0)
        active |= HWINFO_WD_ACTIVE(HWINFO_WD_MCE);
    active |= HWINFO_WD_ACTIVE(HWINFO_WD_LOCKUP) | HWINFO_WD_ACTIVE(HWINFO_WD_HUNG) |
              HWINFO_WD_ACTIVE(HWINFO_WD_STORM);
    for (uint32_t i = 0; i < NVME_MAX; i++)
        nvme_warning[i] = -1;
    __atomic_store_n(&started, true, __ATOMIC_RELEASE);
    struct thread *t = thread_create("watchdog", watchdog_main, NULL);
    if (t == NULL) {
        klog_warn("Watchdog: no thread (out of memory); only tests' checks run");
        return;
    }
    thread_detach(t);
    __atomic_store_n(&thread_running, true, __ATOMIC_RELEASE);
    /* K371: the HPET's NMI watches what this thread can't (it needs the
     * scheduler); the chipset's TCO watchdog is only looked at. */
    hpet_nmi_start();
    tco_probe();
    klog_ok("Watchdog: looking once a second (throttling: %s, machine checks: %u bank(s), "
            "lockups after %us (interrupts off: %us), hung threads after %us, storms over %u/s, "
            "NVMe)",
            (active & HWINFO_WD_ACTIVE(HWINFO_WD_THROTTLE)) ? "yes" : "not readable",
            mca_banks, limits.lockup_s, limits.hard_s, limits.hung_s, limits.storm_per_s);
}

/* ------------------------------------------------------------- answers -- */

void watchdog_read(struct hwinfo_watchdog *out)
{
    uint64_t flags = spin_lock_irqsave(&ring_lock);
    out->total = total_events;
    out->event_count = wd_ring_copy(&ring, out->events, HWINFO_WD_EVENTS_MAX);
    for (uint32_t k = 0; k < HWINFO_WD_KINDS; k++)
        out->counts[k] = counts[k];
    for (uint32_t b = 0; b < HWINFO_WD_BANKS_MAX; b++)
        out->mca_corrected[b] = mca_corrected[b];
    spin_unlock_irqrestore(&ring_lock, flags);
    out->rounds = rounds;
    out->active = __atomic_load_n(&active, __ATOMIC_RELAXED);
    if (!started)
        out->active = 0;
    out->mca_banks = mca_banks;
    out->throttle_active = throttle_now;
    out->period_ms = limits.period_ms;
    out->lockup_s = limits.lockup_s;
    out->hung_s = limits.hung_s;
    out->storm_per_s = limits.storm_per_s;
    out->log_per_min = limits.log_per_min;
}

void watchdog_crash_report(void)
{
    /* No lock: the crash may be inside one. */
    uint64_t newest = ring.next_seq - 1;
    if (newest == 0 && total_events == 0) {
        kprintf_unlocked("Watchdog: nothing noticed\n");
        return;
    }
    kprintf_unlocked("Watchdog: %lu event(s) (lockups %lu, hung threads %lu, storms %lu, "
                     "machine checks %lu, throttling %lu); the last:\n", total_events,
                     counts[HWINFO_WD_LOCKUP], counts[HWINFO_WD_HUNG], counts[HWINFO_WD_STORM],
                     counts[HWINFO_WD_MCE], counts[HWINFO_WD_THROTTLE]);
    uint64_t show = newest < 8 ? newest : 8;
    if (show > ring.size)
        show = ring.size;
    for (uint64_t seq = newest - show + 1; seq <= newest; seq++) {
        const struct hwinfo_wd_event *e = &ring.slots[(seq - 1) % ring.size];
        char text[sizeof e->text];
        memcpy(text, e->text, sizeof text);
        text[sizeof text - 1] = '\0';
        kprintf_unlocked("  [%4lu.%03lu] %s\n", e->uptime_ms / 1000, e->uptime_ms % 1000, text);
    }
}

/* --------------------------------------------------------------- tests -- */

struct watchdog_limits watchdog_get_limits(void)
{
    return limits;
}

void watchdog_set_limits(const struct watchdog_limits *l)
{
    mutex_lock(&round_lock);
    limits = *l;
    if (limits.period_ms == 0)
        limits.period_ms = 1000;
    nvme_next_ms = 0;               /* a new NVMe period starts now        */
    mutex_unlock(&round_lock);
}

uint64_t watchdog_count(uint32_t kind)
{
    return kind < HWINFO_WD_KINDS ? __atomic_load_n(&counts[kind], __ATOMIC_RELAXED) : 0;
}

uint32_t watchdog_find_events(uint32_t kind, const char *needle, struct hwinfo_wd_event *out)
{
    static struct hwinfo_wd_event copy[HWINFO_WD_EVENTS_MAX];
    static struct mutex find_lock = MUTEX_INIT(find_lock, "watchdog find");
    mutex_lock(&find_lock);
    uint64_t flags = spin_lock_irqsave(&ring_lock);
    uint32_t n = wd_ring_copy(&ring, copy, HWINFO_WD_EVENTS_MAX);
    spin_unlock_irqrestore(&ring_lock, flags);
    uint32_t found = 0;
    for (uint32_t i = n; i-- > 0;)
        if (copy[i].kind == kind && (needle == NULL || strstr(copy[i].text, needle) != NULL)) {
            if (found++ == 0 && out != NULL)
                *out = copy[i];
        }
    mutex_unlock(&find_lock);
    return found;
}
