/*
 * tlb.c - where TLB invalidations come from (PLAN.md K254). Read
 * tlb_stats.h, and tlb.h for the invalidations themselves.
 *
 * WHY "WHO ASKED" MATTERS
 * A kernel-half change goes to every processor (tlb.h), so on a machine
 * with twelve of them each one is worth up to eleven interrupts. The
 * cause alone ("kernel free") does not say which code frees memory over
 * and over at idle; the call chain does. vmm_free and vmm_unmap_physical
 * pass their frame pointer here and the chain of the next return
 * addresses is counted in a small table. The table is a debugging aid,
 * not an exact census: when it is full, new chains are only counted in
 * `others`.
 */
#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/tlb_stats.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/probe.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "lib/elf_symbols.h"
#include "lib/kprintf.h"
#include "lib/string.h"

/* Kernel stacks are in the upper half of the address space. */
#define KERNEL_SPACE_START 0xffff800000000000ull
#define CALLERS_MAX 48

static struct tlb_caller callers[CALLERS_MAX];
static size_t caller_count;
static uint64_t others;                 /* chains that found no free slot */
static struct spinlock callers_lock = SPINLOCK_INIT("tlb callers");

static const char *const cause_names[TLB_CAUSES] = {
    [TLB_CAUSE_KERNEL_FREE]    = "kernel free (batch)",
    [TLB_CAUSE_KERNEL_FREE_LOCAL] = "kernel free (local)",
    [TLB_CAUSE_KERNEL_DEVICE]  = "kernel device unmap",
    [TLB_CAUSE_KERNEL_OTHER]   = "kernel other",
    [TLB_CAUSE_USER_UNMAP]     = "user unmap",
    [TLB_CAUSE_USER_REPLACE]   = "user replace",
    [TLB_CAUSE_USER_PROTECT]   = "user protect",
    [TLB_CAUSE_USER_DIRTY]     = "user dirty bits",
    [TLB_CAUSE_LEAVE_SPACE]    = "leave space",
};

bool tlb_lazy_allowed = true;

void tlb_lazy_allow(bool allowed)
{
    __atomic_store_n(&tlb_lazy_allowed, allowed, __ATOMIC_SEQ_CST);
}

const char *tlb_cause_name(enum tlb_cause cause)
{
    return (unsigned)cause < TLB_CAUSES ? cause_names[cause] : "?";
}

void tlb_stats_total(struct tlb_cause_counts out[TLB_CAUSES], uint64_t *lazy_flushes)
{
    memset(out, 0, TLB_CAUSES * sizeof *out);
    *lazy_flushes = 0;
    /* Each CPU writes its own counts (relaxed atomic stores, tlb_count);
     * a read here may be a moment old, never torn. */
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        const struct cpu *c = cpu_at(i);
        if (c == NULL)
            continue;
        for (int k = 0; k < TLB_CAUSES; k++) {
            const struct tlb_cause_counts *n = &c->tlb_counts[k];
            out[k].changes += __atomic_load_n(&n->changes, __ATOMIC_RELAXED);
            out[k].remote += __atomic_load_n(&n->remote, __ATOMIC_RELAXED);
            out[k].ipis += __atomic_load_n(&n->ipis, __ATOMIC_RELAXED);
            out[k].deferred += __atomic_load_n(&n->deferred, __ATOMIC_RELAXED);
            out[k].forced += __atomic_load_n(&n->forced, __ATOMIC_RELAXED);
        }
        *lazy_flushes += __atomic_load_n(&c->tlb_lazy_flushes, __ATOMIC_RELAXED);
    }
}

void tlb_note_kernel_caller(enum tlb_cause cause, uint64_t rbp)
{
    /* Walk the frame-pointer chain (stacktrace.c explains it) with the
     * fault-safe probes: TLB_CALLER_DEPTH return addresses, starting with
     * the caller of the vmm function whose frame `rbp` is. */
    uint64_t from[TLB_CALLER_DEPTH] = { 0 };
    for (int d = 0; d < TLB_CALLER_DEPTH; d++) {
        uint64_t next, ret;
        if (rbp < KERNEL_SPACE_START || (rbp & 7) != 0 ||
            probe_read_u64((const void *)rbp, &next) != 0 ||
            probe_read_u64((const void *)(rbp + 8), &ret) != 0)
            break;
        from[d] = ret;
        if (next <= rbp)                /* frames lie further up the stack */
            break;
        rbp = next;
    }

    uint64_t flags = spin_lock_irqsave(&callers_lock);
    size_t i = 0;
    while (i < caller_count &&
           (callers[i].cause != cause ||
            memcmp(callers[i].from, from, sizeof from) != 0))
        i++;
    if (i < caller_count) {
        callers[i].count++;
    } else if (caller_count < CALLERS_MAX) {
        memcpy(callers[i].from, from, sizeof from);
        callers[i].cause = cause;
        callers[i].count = 1;
        caller_count++;
    } else {
        others++;
    }
    spin_unlock_irqrestore(&callers_lock, flags);
}

size_t tlb_callers(struct tlb_caller *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&callers_lock);
    size_t n = caller_count < max ? caller_count : max;
    /* The most frequent first: pick the largest of the rest, n times. */
    bool taken[CALLERS_MAX] = { false };
    for (size_t k = 0; k < n; k++) {
        size_t best = CALLERS_MAX;
        for (size_t i = 0; i < caller_count; i++)
            if (!taken[i] && (best == CALLERS_MAX || callers[i].count > callers[best].count))
                best = i;
        taken[best] = true;
        out[k] = callers[best];
    }
    spin_unlock_irqrestore(&callers_lock, flags);
    return n;
}

void tlb_stats_print(void (*print)(const char *format, ...))
{
    struct tlb_cause_counts total[TLB_CAUSES];
    uint64_t lazy_flushes;
    tlb_stats_total(total, &lazy_flushes);
    print("TLB invalidations since boot, by cause (PLAN.md K254):\n");
    print("  %-20s %10s %10s %10s %10s %8s\n", "CAUSE", "CHANGES", "TO OTHERS", "IPIS",
            "LAZY NOTE", "FORCED");
    for (int k = 0; k < TLB_CAUSES; k++) {
        const struct tlb_cause_counts *n = &total[k];
        if (n->changes == 0)
            continue;
        print("  %-20s %10lu %10lu %10lu %10lu %8lu\n", tlb_cause_name((enum tlb_cause)k),
                n->changes, n->remote, n->ipis, n->deferred, n->forced);
    }
    print("  Sleeping CPUs flushed their whole TLB on waking %lu times instead.\n",
            lazy_flushes);

    /* The list is big for a stack: one static copy, one reader at a time
     * (the kernel shell's `cpus tlb` and SYS_STATS's STATS_REPORT_TLB). */
    static struct tlb_caller list[CALLERS_MAX];
    static struct mutex list_mutex = MUTEX_INIT(list_mutex, "tlb callers report");
    mutex_lock(&list_mutex);
    size_t n = tlb_callers(list, CALLERS_MAX);
    if (n == 0) {
        mutex_unlock(&list_mutex);
        return;
    }
    print("Kernel-half unmaps by caller (most frequent first):\n");
    for (size_t i = 0; i < n && i < 16; i++) {
        char where[TLB_CALLER_DEPTH][64];
        for (int d = 0; d < TLB_CALLER_DEPTH; d++) {
            where[d][0] = '\0';
            if (list[i].from[d] != 0)
                elf_symbol_format(NULL, 0, list[i].from[d], where[d], sizeof where[d]);
        }
        print("  %8lu  %-14s %s%s%s%s%s\n", list[i].count,
                list[i].cause == TLB_CAUSE_KERNEL_DEVICE ? "device" : "free", where[0],
                where[1][0] ? " < " : "", where[1], where[2][0] ? " < " : "", where[2]);
    }
    mutex_unlock(&list_mutex);
    uint64_t flags = spin_lock_irqsave(&callers_lock);
    uint64_t rest = others;
    spin_unlock_irqrestore(&callers_lock, flags);
    if (rest != 0)
        print("  %8lu  (other callers: the table is full)\n", rest);
}
