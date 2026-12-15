/*
 * kheap_track.c - record who allocated each live kernel heap block while a
 * leak test asks for it (PLAN.md K375). See kheap_track.h.
 *
 * THE TABLE
 * An open-addressing hash table keyed by the block's address, with linear
 * probing and backward-shift deletion (Knuth 6.4, algorithm R): a removal
 * moves the later members of its probe run back instead of leaving a
 * "deleted" marker, so the table never fills up with markers however many
 * blocks come and go while tracking is on. It has twice the requested
 * capacity in slots (a power of two), so a probe run stays short; when the
 * live blocks reach the capacity, further ones are counted as `missed` and
 * the report says the picture is incomplete.
 *
 * THE CALLERS
 * The kernel is built with frame pointers (GNUmakefile), so kmalloc's own
 * rbp starts a chain of saved rbp / return address pairs (see
 * arch/x86_64/stacktrace.c). It is read with the fault-safe probe: an
 * entry from user space or an interrupt stub may leave a user rbp at the
 * end of the chain, and the walk stops at the first value that is not a
 * kernel stack address or whose return address is not kernel code.
 *
 * LOCKING
 * track_lock (interrupts off: kmalloc runs in interrupt handlers) is
 * taken AFTER kmalloc has dropped every heap lock and BEFORE kfree takes
 * any, so it never nests with them. kheap_tracking is read without the
 * lock as a hint; the table pointer is checked again under it.
 */
#include <stdint.h>
#include <stdbool.h>
#include "mm/kheap.h"
#include "mm/kheap_track.h"
#include "arch/x86_64/probe.h"
#include "lib/elf_symbols.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "sync/spinlock.h"

extern const char __kernel_text_start[];
extern const char __kernel_text_end[];

#define KERNEL_SPACE_START 0xffff800000000000ull
#define MAX_CAPACITY       65536
#define MAX_GROUPS         16        /* report: groups kept for printing */

struct track_record {
    uintptr_t ptr;                   /* 0: slot empty */
    uint32_t  size;                  /* bytes asked for at kmalloc */
    uint32_t  marked;                /* report: already counted in a group */
    uint64_t  frames[KHEAP_TRACK_FRAMES];
};

bool kheap_tracking;
static struct spinlock track_lock = SPINLOCK_INIT("kheap track");
static struct track_record *table;   /* NULL when off */
static size_t table_slots;           /* a power of two */
static size_t table_capacity;        /* live records allowed */
static size_t table_live;
static uint64_t table_missed;        /* blocks not recorded: table full */

/* Group copies, printed by kheap_track_report outside track_lock (one
 * reporter at a time: the tracking user). */
struct track_group {
    struct track_record first;
    size_t count;
    uint64_t bytes;
};
static struct track_group groups[MAX_GROUPS];

static inline size_t home_slot(uintptr_t ptr)
{
    uint64_t x = (uint64_t)ptr;      /* splitmix64's finaliser */
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return (size_t)x & (table_slots - 1);
}

static void walk_callers(uint64_t rbp, uint64_t frames[KHEAP_TRACK_FRAMES])
{
    for (int i = 0; i < KHEAP_TRACK_FRAMES; i++)
        frames[i] = 0;
    for (int i = 0; i < KHEAP_TRACK_FRAMES; i++) {
        if (rbp < KERNEL_SPACE_START || (rbp & 7) != 0)
            return;
        uint64_t next, ret;
        if (probe_read_u64((const void *)rbp, &next) != 0 ||
            probe_read_u64((const void *)(rbp + 8), &ret) != 0)
            return;
        if (ret < (uint64_t)__kernel_text_start || ret >= (uint64_t)__kernel_text_end)
            return;
        frames[i] = ret - 1;         /* inside the call instruction */
        if (next <= rbp)             /* stacks grow down: older is higher */
            return;
        rbp = next;
    }
}

void kheap_track_note_alloc(void *ptr, size_t size, uint64_t frame)
{
    if (ptr == NULL)
        return;
    /* Walk before the lock: the probes are the slow part. */
    struct track_record r = { .ptr = (uintptr_t)ptr };
    walk_callers(frame, r.frames);
    r.size = (uint32_t)(size > UINT32_MAX ? UINT32_MAX : size);
    uint64_t flags = spin_lock_irqsave(&track_lock);
    if (table != NULL) {
        if (table_live >= table_capacity) {
            table_missed++;
        } else {
            size_t i = home_slot(r.ptr);
            while (table[i].ptr != 0 && table[i].ptr != r.ptr)
                i = (i + 1) & (table_slots - 1);
            /* The same address twice means it was freed past kfree (it
             * can't be: kfree drops it first) - keep the newer record. */
            if (table[i].ptr == 0)
                table_live++;
            table[i] = r;
        }
    }
    spin_unlock_irqrestore(&track_lock, flags);
}

void kheap_track_note_free(const void *ptr)
{
    if (ptr == NULL)
        return;
    uint64_t flags = spin_lock_irqsave(&track_lock);
    if (table != NULL) {
        size_t mask = table_slots - 1;
        size_t i = home_slot((uintptr_t)ptr);
        while (table[i].ptr != 0 && table[i].ptr != (uintptr_t)ptr)
            i = (i + 1) & mask;
        if (table[i].ptr != 0) {
            /* Backward shift: move each later member of the run whose
             * home is not between the hole and itself into the hole. */
            size_t hole = i, j = i;
            for (;;) {
                j = (j + 1) & mask;
                if (table[j].ptr == 0)
                    break;
                size_t home = home_slot(table[j].ptr);
                bool stays = hole <= j ? (hole < home && home <= j)
                                       : (hole < home || home <= j);
                if (!stays) {
                    table[hole] = table[j];
                    hole = j;
                }
            }
            table[hole].ptr = 0;
            table_live--;
        }
        /* Not found: a block made before tracking started. */
    }
    spin_unlock_irqrestore(&track_lock, flags);
}

int kheap_track_start(size_t capacity)
{
    if (capacity == 0 || capacity > MAX_CAPACITY)
        return -EINVAL;
    size_t slots = 1;
    while (slots < capacity * 2)
        slots <<= 1;
    /* Made with tracking off, so the table does not record itself. */
    struct track_record *t = kzalloc(slots * sizeof *t);
    if (t == NULL)
        return -ENOMEM;
    uint64_t flags = spin_lock_irqsave(&track_lock);
    if (table != NULL) {
        spin_unlock_irqrestore(&track_lock, flags);
        kfree(t);
        return -EBUSY;
    }
    table = t;
    table_slots = slots;
    table_capacity = capacity;
    table_live = 0;
    table_missed = 0;
    __atomic_store_n(&kheap_tracking, true, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&track_lock, flags);
    return 0;
}

void kheap_track_stop(void)
{
    uint64_t flags = spin_lock_irqsave(&track_lock);
    struct track_record *t = table;
    table = NULL;
    __atomic_store_n(&kheap_tracking, false, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&track_lock, flags);
    kfree(t);                        /* tracking is off: not looked up */
}

void kheap_track_reset(void)
{
    uint64_t flags = spin_lock_irqsave(&track_lock);
    if (table != NULL) {
        memset(table, 0, table_slots * sizeof *table);
        table_live = 0;
        table_missed = 0;
    }
    spin_unlock_irqrestore(&track_lock, flags);
}

size_t kheap_track_live(void)
{
    uint64_t flags = spin_lock_irqsave(&track_lock);
    size_t live = table != NULL ? table_live : 0;
    spin_unlock_irqrestore(&track_lock, flags);
    return live;
}

bool kheap_track_lookup(const void *ptr, uint64_t *caller)
{
    bool found = false;
    uint64_t flags = spin_lock_irqsave(&track_lock);
    if (table != NULL && ptr != NULL) {
        size_t i = home_slot((uintptr_t)ptr);
        while (table[i].ptr != 0 && table[i].ptr != (uintptr_t)ptr)
            i = (i + 1) & (table_slots - 1);
        if (table[i].ptr != 0) {
            found = true;
            if (caller != NULL)
                *caller = table[i].frames[0];
        }
    }
    spin_unlock_irqrestore(&track_lock, flags);
    return found;
}

size_t kheap_track_report(size_t max_groups)
{
    if (max_groups > MAX_GROUPS)
        max_groups = MAX_GROUPS;
    size_t ngroups = 0, other_groups = 0, live;
    uint64_t missed;
    /* Group by call chain under the lock (quadratic in the live records:
     * a leak report holds a handful), copy out, print after. */
    uint64_t flags = spin_lock_irqsave(&track_lock);
    if (table == NULL) {
        spin_unlock_irqrestore(&track_lock, flags);
        kprintf("kheap track: not on\n");
        return 0;
    }
    live = table_live;
    missed = table_missed;
    for (size_t i = 0; i < table_slots; i++)
        table[i].marked = 0;
    for (size_t i = 0; i < table_slots; i++) {
        if (table[i].ptr == 0 || table[i].marked)
            continue;
        struct track_group g = { .first = table[i] };
        for (size_t j = i; j < table_slots; j++) {
            if (table[j].ptr == 0 || table[j].marked ||
                memcmp(table[j].frames, table[i].frames, sizeof table[i].frames) != 0)
                continue;
            table[j].marked = 1;
            g.count++;
            g.bytes += table[j].size;
        }
        if (ngroups < max_groups)
            groups[ngroups++] = g;
        else
            other_groups++;
    }
    spin_unlock_irqrestore(&track_lock, flags);

    kprintf("kheap track: %zu live block(s) made while tracking%s\n", live,
            missed != 0 ? " (INCOMPLETE: the table was full)" : "");
    if (missed != 0)
        kprintf("kheap track: %lu block(s) not recorded\n", (unsigned long)missed);
    for (size_t g = 0; g < ngroups; g++) {
        kprintf("kheap track: %zu x, %lu bytes, e.g. %p (%u bytes):\n", groups[g].count,
                (unsigned long)groups[g].bytes, (void *)groups[g].first.ptr,
                groups[g].first.size);
        for (int f = 0; f < KHEAP_TRACK_FRAMES && groups[g].first.frames[f] != 0; f++) {
            char where[96];
            elf_symbol_format(NULL, 0, groups[g].first.frames[f], where, sizeof where);
            kprintf("    %p  %s\n", (void *)groups[g].first.frames[f], where);
        }
    }
    if (other_groups != 0)
        kprintf("kheap track: %zu more call chain(s) not shown\n", other_groups);
    return live;
}
