/*
 * kheap_track_test.c - tests for the heap's allocation record
 * (kheap_track.h, PLAN.md K375): it must name the caller of every block
 * made while it is on, forget every block freed, survive many blocks
 * coming and going (its hash table's backward-shift deletion), and refuse
 * a second user.
 *
 * Other threads allocate while a test runs, so the tests only ask about
 * their own blocks (kheap_track_lookup), never about the total.
 */
#include <stdint.h>
#include "mm/kheap.h"
#include "mm/kheap_track.h"
#include "lib/elf_symbols.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"

/* Does `address` lie in the function called `name`? */
static bool in_function(uint64_t address, const char *name)
{
    struct elf_symbol sym;
    if (!kernel_symbol_lookup(address, &sym))
        return false;
    size_t n = strlen(name);
    return sym.name_length == n && memcmp(sym.name, name, n) == 0;
}

/* Not inlined: the record must name THIS function as the caller. */
static __attribute__((noinline)) void *allocate_here(size_t size)
{
    void *p = kmalloc(size);
    __asm__ volatile("" ::: "memory");   /* keep the call a call, not a jump */
    return p;
}

KTEST(kheap_track_names_the_caller_and_forgets_freed_blocks)
{
    KCHECK_EQ(kheap_track_start(0), -EINVAL);
    KCHECK_EQ(kheap_track_start(65537), -EINVAL);
    int err = kheap_track_start(4096);
    KCHECK_EQ(err, 0);
    if (err != 0)
        return;
    KCHECK_EQ(kheap_track_start(16), -EBUSY);   /* one user at a time */

    /* Small and large blocks, many of them: the table's probe runs get
     * long enough for deletions to shift members back. */
    enum { N = 600 };
    static void *blocks[N];
    int made = 0;
    for (; made < N; made++) {
        blocks[made] = allocate_here(made % 50 == 0 ? 5000 : 24 + (size_t)made % 200);
        if (blocks[made] == NULL)
            break;
    }
    KCHECK_EQ(made, N);
    bool all_named = true;
    for (int i = 0; i < made; i++) {
        uint64_t caller = 0;
        if (!kheap_track_lookup(blocks[i], &caller) || !in_function(caller, "allocate_here"))
            all_named = false;
    }
    KCHECK(all_named);
    KCHECK(kheap_track_live() >= (size_t)made);

    /* Free every other one: those are gone, the rest still found. */
    for (int i = 0; i < made; i += 2)
        kfree(blocks[i]);
    bool right = true;
    for (int i = 1; i < made; i += 2)
        if (!kheap_track_lookup(blocks[i], NULL))
            right = false;
    KCHECK(right);

    /* A reset forgets everything recorded so far, and recording goes on. */
    kheap_track_reset();
    bool forgotten = true;
    for (int i = 1; i < made; i += 2)
        if (kheap_track_lookup(blocks[i], NULL))
            forgotten = false;
    KCHECK(forgotten);
    void *late = allocate_here(40);
    KCHECK(late != NULL);
    KCHECK(kheap_track_lookup(late, NULL));
    kfree(late);
    KCHECK(!kheap_track_lookup(late, NULL));
    for (int i = 1; i < made; i += 2)
        kfree(blocks[i]);           /* untracked now: must be harmless */

    kheap_track_stop();
    KCHECK_EQ(kheap_track_live(), 0);
    void *off = allocate_here(40);
    KCHECK(!kheap_track_lookup(off, NULL));
    kfree(off);
    kheap_track_stop();             /* stopping twice does nothing */
}

KTEST(kheap_track_counts_what_does_not_fit)
{
    int err = kheap_track_start(8);
    KCHECK_EQ(err, 0);
    if (err != 0)
        return;
    /* More than the capacity: the extra ones are not recorded (and the
     * report says it is incomplete); nothing breaks. */
    enum { N = 40 };
    void *blocks[N];
    int recorded = 0;
    for (int i = 0; i < N; i++) {
        blocks[i] = allocate_here(32);
        KCHECK(blocks[i] != NULL);
        if (blocks[i] != NULL && kheap_track_lookup(blocks[i], NULL))
            recorded++;
    }
    KCHECK(recorded <= 8);
    KCHECK(kheap_track_live() <= 8);
    KCHECK(kheap_track_report(4) <= 8);
    for (int i = 0; i < N; i++)
        kfree(blocks[i]);
    kheap_track_stop();
}
