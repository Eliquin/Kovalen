/*
 * cpu_idle.c - C-states: hlt, or mwait with the firmware's hints. See
 * cpu_idle.h.
 */
#include "arch/x86_64/cpu_idle.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/tlb.h"
#include "drivers/timer.h"
#include "boot/boot_info.h"
#include "sync/spinlock.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "lib/format.h"
#include "lib/string.h"

/* ------------------------------------------------------------ pure part -- */

void cpu_idle_features_now(struct idle_features *out)
{
    uint32_t a, b, c, d;
    memset(out, 0, sizeof *out);
    cpuid(0, &a, &b, &c, &d);
    uint32_t max_leaf = a;
    cpuid(1, &a, &b, &c, &d);
    out->mwait = (c & (1u << 3)) != 0;
    if (max_leaf >= 5 && out->mwait) {
        cpuid(5, &a, &b, &c, &d);
        out->leaf5_ecx = c;
        out->leaf5_edx = d;
    }
    if (max_leaf >= 6) {
        cpuid(6, &a, &b, &c, &d);
        out->arat = (a & (1u << 2)) != 0;
    }
}

/* MWAIT's hint: bits 7:4 the C-state minus one, bits 3:0 the sub-state. */
static uint32_t hint_cstate(uint32_t hint) { return ((hint >> 4) & 0xF) + 1; }
static uint32_t hint_sub(uint32_t hint)    { return hint & 0xF; }

bool cpu_idle_hint_usable(const struct idle_features *f, uint32_t hint)
{
    if (hint == IDLE_HLT)
        return true;
    if (!f->mwait || hint > 0xFF)
        return false;
    uint32_t n = hint_cstate(hint), sub = hint_sub(hint);
    if (n == 1 && sub == 0)
        return true;                    /* C1: always there with MWAIT */
    if (n > 7 || !(f->leaf5_ecx & 1))
        return false;
    uint32_t count = (f->leaf5_edx >> (4 * n)) & 0xF;
    return sub < count;
}

bool cpu_idle_state_deep(const struct idle_state *s)
{
    if (s->acpi_type >= 3)
        return true;
    return s->hint != IDLE_HLT && hint_cstate(s->hint) >= 2;
}

void cpu_idle_hint_name(uint32_t hint, char *out, size_t size)
{
    static const char *const names[8] = { "C1", "C1", "C3", "C6", "C7", "C8", "C9", "C10" };
    if (hint == IDLE_HLT) {
        strlcpy(out, "C1", size);
        return;
    }
    uint32_t n = hint_cstate(hint), sub = hint_sub(hint);
    const char *base = n < 8 ? names[n] : "C?";
    if (n == 1 && sub == 1)
        strlcpy(out, "C1E", size);
    else if (sub == 0 || n == 1)
        strlcpy(out, base, size);
    else
        ksnprintf(out, size, "%s.%u", base, sub);
}

static void set_state(struct idle_state *s, uint32_t hint, uint32_t latency, uint32_t target)
{
    memset(s, 0, sizeof *s);
    s->hint = hint;
    s->latency_us = latency;
    s->target_us = target;
    cpu_idle_hint_name(hint, s->name, sizeof s->name);
}

void cpu_idle_from_cpuid(const struct idle_features *f, struct idle_table *out)
{
    memset(out, 0, sizeof *out);
    if (!f->mwait) {
        out->source = HWINFO_IDLE_HLT;
        set_state(&out->states[0], IDLE_HLT, 1, 1);
        out->count = 1;
        return;
    }
    out->source = HWINFO_IDLE_CPUID;
    set_state(&out->states[out->count++], 0x00, 1, 1);
    /* C1E's figures as Intel's own tables give them (Linux intel_idle). */
    if (cpu_idle_hint_usable(f, 0x01))
        set_state(&out->states[out->count++], 0x01, 10, 20);
}

void cpu_idle_filter(const struct idle_features *f, struct idle_table *t)
{
    struct idle_table kept;
    memset(&kept, 0, sizeof kept);
    kept.source = t->source;
    for (uint32_t i = 0; i < t->count && i < IDLE_STATES_MAX; i++) {
        struct idle_state s = t->states[i];
        if (s.hint != IDLE_HLT && !f->mwait) {
            if (hint_cstate(s.hint) != 1)
                continue;               /* deeper than C1 needs MWAIT */
            s.hint = IDLE_HLT;          /* C1 by `hlt` */
        }
        if (!cpu_idle_hint_usable(f, s.hint))
            continue;
        if (cpu_idle_state_deep(&s) && !f->arat)
            continue;                   /* the APIC timer would stop */
        if (s.target_us < s.latency_us)
            s.target_us = s.latency_us;
        bool duplicate = false;
        for (uint32_t k = 0; k < kept.count; k++)
            duplicate |= kept.states[k].hint == s.hint;
        if (duplicate)
            continue;
        /* Sorted by latency (insertion; the table is tiny). */
        uint32_t at = kept.count;
        while (at > 0 && kept.states[at - 1].latency_us > s.latency_us) {
            kept.states[at] = kept.states[at - 1];
            at--;
        }
        kept.states[at] = s;
        kept.count++;
    }
    *t = kept;
}

uint64_t cpu_idle_predict(uint64_t until_event_ns, const uint64_t *recent_ns, uint32_t n)
{
    if (n < IDLE_RECENT)
        return until_event_ns;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < IDLE_RECENT; i++)
        sum += recent_ns[i] > 1000000000ull ? 1000000000ull : recent_ns[i];
    uint64_t typical = sum / IDLE_RECENT * 2;
    return typical < until_event_ns ? typical : until_event_ns;
}

uint32_t cpu_idle_choose(const struct idle_table *t, uint64_t predicted_ns)
{
    uint32_t chosen = 0;
    for (uint32_t i = 1; i < t->count && i < IDLE_STATES_MAX; i++)
        if ((uint64_t)t->states[i].target_us * 1000 <= predicted_ns)
            chosen = i;
    return chosen;
}

/* ------------------------------------------------------------- service -- */

/* Two slots: a new table goes into the one not in use, so a processor
 * that read the old one a moment ago still reads a whole table. Readers
 * take no lock; each processor says it is reading (idle_cpu.reading) for
 * the few hundred nanoseconds from loading `active` to copying the state
 * it chose - with interrupts off, before it sleeps, never across a sleep.
 * An install (under install_lock) first waits until no processor is in
 * that window, so nobody can still be reading the slot it is about to
 * write: a reader that starts after the check loads `active` after the
 * previous install switched it, and gets the other slot (sequentially
 * consistent flag store, check and `active` accesses: Dekker's pattern).
 * The wait is bounded (INSTALL_WAIT_NS): a processor stuck in the window
 * (it would have to be frozen with interrupts off) makes the install
 * refuse rather than hang. So the firmware's _CST can be installed again
 * whenever it changes (K258: Notify 0x81 on a charger change). The G3
 * review's limit of two installs, which this replaces, came from readers
 * that said nothing. */
#define INSTALL_WAIT_NS 10000000ull     /* 10 ms: the window is < 1 us */
#define LOG_BURST       4               /* tables logged a second, at most */
struct installed {
    struct idle_table table;
    uint32_t gen;
};
static struct installed slots[2];
static struct installed *volatile active;
static struct spinlock install_lock = SPINLOCK_INIT("cpu idle");
static uint32_t installs;               /* under install_lock: every one */
static uint32_t installs_refused;       /* under install_lock: none waited */
static uint32_t generation;
static bool halt_only;
static bool firmware_told;
static struct idle_features features;

/* Each processor's own (written only by it). */
struct idle_cpu {
    uint32_t gen;                       /* the table these counts are for */
    volatile uint32_t reading;          /* 1: may be reading `active`'s table */
    uint32_t recent_next, recent_count;
    volatile bool sleeping;             /* in cpu_idle_enter's sleep       */
    uint64_t woke_ns;                   /* cpu_idle_switched_out's moment   */
    /* Read by others with atomic loads; written with count_add. */
    volatile uint64_t entries;
    volatile uint64_t usage[IDLE_STATES_MAX];
    volatile uint64_t residency_ns[IDLE_STATES_MAX];
    uint64_t recent[IDLE_RECENT];
    /* Never reset (a new table resets the above): for rates over time. */
    volatile uint64_t all_sleeps, all_slept_ns;
    volatile uint64_t monitor_line[8] __attribute__((aligned(64)));
} __attribute__((aligned(64)));
static struct idle_cpu cpus[MAX_CPUS];

/* A count only its own CPU writes, read by others (the System Monitor,
 * `cpus idle`): a relaxed atomic load and store - no lock prefix, and no
 * data race for the readers' atomic loads. */
static inline void count_add(volatile uint64_t *count, uint64_t n)
{
    __atomic_store_n(count, __atomic_load_n(count, __ATOMIC_RELAXED) + n, __ATOMIC_RELAXED);
}

bool cpu_idle_halt_only(void)
{
    return halt_only;
}

bool cpu_idle_mwait_usable(void)
{
    return features.mwait && !halt_only;
}

void cpu_idle_firmware_told(void)
{
    firmware_told = true;
}

/* Wait until no processor is reading a table (see `struct installed`):
 * true when none is, false after INSTALL_WAIT_NS. The caller's own
 * processor is not idle (it is installing), so it is never waited for. */
static bool readers_gone(void)
{
    uint64_t start = timer_uptime_ns();
    for (uint32_t k = 0; k < MAX_CPUS; k++)
        while (__atomic_load_n(&cpus[k].reading, __ATOMIC_SEQ_CST) != 0) {
            if (timer_uptime_ns() - start > INSTALL_WAIT_NS)
                return false;
            cpu_relax();
        }
    return true;
}

/* False (nothing changed) when a reader did not leave in time. */
static bool install_locked(const struct idle_table *t)
{
    struct installed *slot = active == &slots[0] ? &slots[1] : &slots[0];
    if (active != NULL && !readers_gone()) {
        installs_refused++;
        return false;
    }
    installs++;
    slot->table = *t;
    slot->gen = ++generation;
    __atomic_store_n(&active, slot, __ATOMIC_SEQ_CST);
    return true;
}

static void log_table(const struct idle_table *t)
{
    char line[160];
    size_t used = 0;
    line[0] = '\0';
    for (uint32_t i = 0; i < t->count && used < sizeof line; i++) {
        const struct idle_state *s = &t->states[i];
        if (s->hint == IDLE_HLT)
            used += ksnprintf(line + used, sizeof line - used, "%s%s (hlt)", i ? ", " : "",
                              s->name);
        else
            used += ksnprintf(line + used, sizeof line - used, "%s%s (0x%02x, %u us)",
                              i ? ", " : "", s->name, s->hint, s->latency_us);
    }
    klog_info("CPU idle: %s: %s%s", t->source == HWINFO_IDLE_CST ? "the firmware's _CST"
                                    : t->source == HWINFO_IDLE_CPUID ? "CPUID's C-states"
                                    : "hlt only", line,
              halt_only ? " (boot option idle=halt)" : "");
}

void cpu_idle_init(void)
{
    cpu_idle_features_now(&features);
    halt_only = boot_cmdline_has("idle=halt");
    /* Lazy TLB invalidation for sleeping CPUs (tlb.h): on unless asked. */
    if (boot_cmdline_has("lazytlb=off")) {
        tlb_lazy_allow(false);
        klog_info("CPU idle: lazy TLB invalidation off (boot option lazytlb=off)");
    }
    struct idle_table t;
    if (halt_only) {
        struct idle_features none = { 0 };
        cpu_idle_from_cpuid(&none, &t);
    } else {
        cpu_idle_from_cpuid(&features, &t);
    }
    uint64_t flags = spin_lock_irqsave(&install_lock);
    bool installed = install_locked(&t);
    spin_unlock_irqrestore(&install_lock, flags);
    KASSERT(installed);                 /* the first install: always room */
    log_table(&t);
}

bool cpu_idle_install(const struct idle_table *t)
{
    if (halt_only || t->count == 0 || t->count > IDLE_STATES_MAX)
        return false;
    uint64_t flags = spin_lock_irqsave(&install_lock);
    bool installed = install_locked(t);
    spin_unlock_irqrestore(&install_lock, flags);
    if (!installed) {
        klog_warn("CPU idle: a new table was refused: a processor did not finish reading "
                  "the one in force within %llu ms",
                  (unsigned long long)(INSTALL_WAIT_NS / 1000000));
        return false;
    }
    /* Each table in the log, but not a flood: firmware that notifies all
     * the time (or a test) gets LOG_BURST lines a second, and a count. */
    static uint64_t window_ms, logged, unlogged;    /* under install_lock */
    uint64_t now = timer_uptime_ms();
    flags = spin_lock_irqsave(&install_lock);
    if (now - window_ms >= 1000) {
        window_ms = now;
        logged = 0;
    }
    bool say = logged < LOG_BURST;
    logged++;
    uint64_t quiet = say ? unlogged : 0;
    if (say)
        unlogged = 0;
    else
        unlogged++;
    spin_unlock_irqrestore(&install_lock, flags);
    if (say) {
        if (quiet > 0)
            klog_info("CPU idle: %llu more table(s) were installed (not logged)",
                      (unsigned long long)quiet);
        log_table(t);
    }
    return true;
}

void cpu_idle_install_counts(uint32_t *installed, uint32_t *refused)
{
    uint64_t flags = spin_lock_irqsave(&install_lock);
    *installed = installs;
    *refused = installs_refused;
    spin_unlock_irqrestore(&install_lock, flags);
}

void cpu_idle_table(struct idle_table *out)
{
    uint64_t flags = spin_lock_irqsave(&install_lock);
    struct installed *a = active;
    if (a != NULL)
        *out = a->table;
    else
        memset(out, 0, sizeof *out);
    spin_unlock_irqrestore(&install_lock, flags);
}

/* `monitor` the line, then `sti; mwait` as one step (the STI shadow covers
 * the MWAIT, so an interrupt can't slip in between and be slept through).
 * ECX = 0: no extensions, which every MWAIT (and QEMU's) accepts; an
 * interrupt ends the sleep and is handled at once. */
static inline void monitor_mwait_sti(const volatile void *line, uint32_t hint)
{
    __asm__ volatile ("monitor" : : "a"(line), "c"(0), "d"(0) : "memory");
    __asm__ volatile ("sti\n\tmwait" : : "a"(hint), "c"(0) : "memory");
}

void cpu_idle_enter(void)
{
    uint32_t me = this_cpu_index();
    struct installed *a = NULL;
    if (me < MAX_CPUS) {
        /* Reading the table from here to `hint` below (struct installed:
         * an install waits for this to be 0 again). */
        __atomic_store_n(&cpus[me].reading, 1, __ATOMIC_SEQ_CST);
        a = __atomic_load_n(&active, __ATOMIC_SEQ_CST);
    }
    if (a == NULL || a->table.count == 0) {
        if (me < MAX_CPUS)
            __atomic_store_n(&cpus[me].reading, 0, __ATOMIC_RELEASE);
        tlb_lazy_enter();               /* see below */
        cpu_enable_interrupts_and_halt();
        tlb_lazy_leave();
        return;
    }
    struct idle_cpu *c = &cpus[me];
    uint32_t gen = a->gen;
    if (c->gen != gen) {                /* a new table: count from zero */
        for (uint32_t k = 0; k < IDLE_STATES_MAX; k++) {
            __atomic_store_n(&c->usage[k], 0, __ATOMIC_RELAXED);
            __atomic_store_n(&c->residency_ns[k], 0, __ATOMIC_RELAXED);
        }
        c->recent_count = c->recent_next = 0;
        __atomic_store_n(&c->entries, 0, __ATOMIC_RELAXED);
        c->gen = gen;
    }
    uint64_t start = timer_uptime_ns();
    uint64_t next = timer_next_event_ns(start);
    uint64_t until = next > start ? next - start : 0;
    uint32_t i = cpu_idle_choose(&a->table, cpu_idle_predict(until, c->recent, c->recent_count));
    uint32_t hint = a->table.states[i].hint;
    /* Done with the table: from here on only `i`, `hint` and our own
     * counts. (Release: the reads above happen before an installer sees
     * the 0 and writes the slot.) */
    __atomic_store_n(&c->reading, 0, __ATOMIC_RELEASE);

    c->woke_ns = 0;
    c->sleeping = true;
    /* LAZY CPUS (tlb.h, PLAN.md K254): asleep, this CPU is not woken for
     * TLB shootdowns; it is told instead, and catches up as it wakes - at
     * the start of the interrupt that wakes it (idt.c), or below if the
     * sleep ended without one. From here to the sleep it touches only
     * this file's static data and its own stack: mappings that never
     * change. */
    tlb_lazy_enter();
    if (hint == IDLE_HLT)
        cpu_enable_interrupts_and_halt();
    else
        monitor_mwait_sti(c->monitor_line, hint);
    /* Awake, interrupts on: the interrupt was handled - and if it made a
     * thread ready, that thread ran first and cpu_idle_switched_out wrote
     * down when the sleep ended. */
    interrupts_disable();
    tlb_lazy_leave();                   /* mwait may end without an interrupt */
    uint64_t end = c->sleeping ? timer_uptime_ns() : c->woke_ns;
    c->sleeping = false;
    uint64_t slept = end > start ? end - start : 0;
    count_add(&c->usage[i], 1);
    count_add(&c->residency_ns[i], slept);
    count_add(&c->entries, 1);
    count_add(&c->all_sleeps, 1);
    count_add(&c->all_slept_ns, slept);
    c->recent[c->recent_next] = slept;
    c->recent_next = (c->recent_next + 1) % IDLE_RECENT;
    if (c->recent_count < IDLE_RECENT)
        c->recent_count++;
    interrupts_enable();
}

void cpu_idle_switched_out(uint64_t now_ns)
{
    uint32_t me = this_cpu_index();
    if (me >= MAX_CPUS)
        return;
    struct idle_cpu *c = &cpus[me];
    if (c->sleeping) {
        c->woke_ns = now_ns;
        c->sleeping = false;
    }
}

void cpu_idle_report(struct hwinfo_cpu_power *out)
{
    if (features.mwait)
        out->flags |= HWINFO_CPUPM_MWAIT;
    if (features.arat)
        out->flags |= HWINFO_CPUPM_ARAT;
    if (halt_only)
        out->flags |= HWINFO_CPUPM_IDLE_HALT;
    if (firmware_told)
        out->flags |= HWINFO_CPUPM_OSC;
    /* Under install_lock: no install writes the slot while we read it. */
    uint64_t lock_flags = spin_lock_irqsave(&install_lock);
    struct installed *a = __atomic_load_n(&active, __ATOMIC_ACQUIRE);
    if (a == NULL) {
        spin_unlock_irqrestore(&install_lock, lock_flags);
        return;
    }
    out->idle_source = a->table.source;
    out->cstate_count = a->table.count;
    for (uint32_t i = 0; i < a->table.count && i < HWINFO_CSTATES_MAX; i++) {
        struct hwinfo_cstate *o = &out->cstates[i];
        const struct idle_state *s = &a->table.states[i];
        strlcpy(o->name, s->name, sizeof o->name);
        o->mwait_hint = s->hint;
        o->latency_us = s->latency_us;
        o->target_us = s->target_us;
        uint64_t usage = 0, ns = 0;
        for (uint32_t k = 0; k < MAX_CPUS; k++) {
            const struct idle_cpu *c = &cpus[k];
            if (__atomic_load_n(&c->gen, __ATOMIC_RELAXED) != a->gen)
                continue;
            usage += __atomic_load_n(&c->usage[i], __ATOMIC_RELAXED);
            ns += __atomic_load_n(&c->residency_ns[i], __ATOMIC_RELAXED);
        }
        o->usage = usage;
        o->residency_us = ns / 1000;
    }
    uint64_t entries = 0;
    for (uint32_t k = 0; k < MAX_CPUS; k++)
        if (__atomic_load_n(&cpus[k].gen, __ATOMIC_RELAXED) == a->gen)
            entries += __atomic_load_n(&cpus[k].entries, __ATOMIC_RELAXED);
    out->idle_entries = entries;
    spin_unlock_irqrestore(&install_lock, lock_flags);
}

void cpu_idle_cpu_totals(uint32_t index, uint64_t *sleeps, uint64_t *slept_ns)
{
    *sleeps = index < MAX_CPUS ? __atomic_load_n(&cpus[index].all_sleeps, __ATOMIC_RELAXED) : 0;
    *slept_ns = index < MAX_CPUS ? __atomic_load_n(&cpus[index].all_slept_ns, __ATOMIC_RELAXED)
                                 : 0;
}
