/*
 * rgroup.h - resource groups: a set of processes that share limits and
 * whose use of the machine is counted together.
 *
 * WHY
 * A process alone is the wrong unit for some limits: a program that starts
 * helpers (a build, a media converter, later an AI agent and the tools it
 * runs - docs/AI.md, principles P2, P8 and FR-13) must be limited as one.
 * Linux has cgroups, Windows job objects; this is Kovalen's general,
 * kernel-level form - nothing in it knows what runs inside.
 *
 * WHAT A GROUP HOLDS
 *  - a MEMORY LIMIT: the pages promised to all its processes together
 *    (mm/user_memory.c's commit accounting) may not exceed it. A program
 *    that asks for more gets -ENOMEM at the request - the group runs out,
 *    the rest of the machine doesn't feel it.
 *  - a CPU CAP: in each RGROUP_PERIOD_NS, its threads together may run at
 *    most cap/1000 of the time of all processors (300 = 30 % of the
 *    machine). A group that used its share waits, in user mode, until the
 *    next period begins (what it ran past the share - up to a tick per
 *    processor - is taken from the next period: rgroup.c, K387); its threads never stop inside the kernel (they
 *    hold no lock and finish what they do first). Everyone else runs as
 *    before. This is what keeps a background job - however low its
 *    priority - from keeping every processor busy, hot and drawing the
 *    battery (docs/AI.md section 7).
 *  - COUNTERS: CPU time, promised pages, members, periods spent capped,
 *    and the bytes its processes read from and wrote to disks (G5,
 *    rgroup_charge_io; what counts is said in block/block.c, "WHO THE
 *    DISK TRAFFIC IS CHARGED TO"), and an ESTIMATE of the processor
 *    package's energy its members used (G6, the power kit:
 *    rgroup_charge_energy, once a second; docs/POWER.md) - what docs/AI.md
 *    FR-13's energy budgets will be built on.
 *
 * MEMBERSHIP IS FIXED FOR A PROCESS'S LIFE
 * A process gets its group when it is made (its parent's, or one named at
 * spawn: process_spawn_grouped) and keeps it; it holds a reference until
 * it is freed. So the scheduler can follow p->rgroup without a lock: the
 * group outlives every thread of every member.
 *
 * LOCKING
 * Each group has one spinlock, a LEAF: nothing else is taken while it is
 * held, so the scheduler may take it with its run queue lock held. The
 * counters read without it are atomic.
 */
#ifndef SCHED_RGROUP_H
#define SCHED_RGROUP_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "sync/spinlock.h"

/* The length of a CPU-cap period. Short enough that a capped group's
 * pauses are short (at most this); long enough that a period holds many
 * ticks and the share is measured well. */
#define RGROUP_PERIOD_NS   (100ull * 1000000ull)
#define RGROUP_NAME_MAX    32
#define RGROUP_CPU_CAP_MAX 1000             /* permille of the machine */

struct rgroup {
    uint64_t        magic;
    uint32_t        references;             /* atomic                     */
    uint64_t        id;
    char            name[RGROUP_NAME_MAX];
    struct spinlock lock;                   /* a leaf; see LOCKING        */

    /* Limits (under lock; read atomically). 0: none. */
    uint64_t        memory_limit_pages;
    uint32_t        cpu_cap_permille;

    /* Counters (atomic). */
    uint64_t        committed_pages;        /* promised to its members    */
    uint64_t        cpu_ns;                 /* run by its threads, total  */
    uint32_t        members;                /* processes in it now        */
    uint64_t        capped_periods;         /* periods it ran out of time */
    uint64_t        disk_read_bytes;        /* read from disks for it     */
    uint64_t        disk_written_bytes;     /* written to disks for it    */
    uint64_t        energy_uj;              /* ESTIMATED package energy of
                                               its members (the power kit,
                                               docs/POWER.md; FR-13)      */

    /* The CPU cap's period (under lock). */
    uint64_t        period_start_ns;
    uint64_t        period_used_ns;
    bool            throttled;              /* also read atomically       */
};

/* A new group with no limits; one reference for the caller. NULL when
 * there is no memory. `name` is copied (cut to RGROUP_NAME_MAX - 1). */
struct rgroup *rgroup_create(const char *name);
void rgroup_hold(struct rgroup *g);
/* Drop a reference; the last one frees the group (safe with interrupts
 * off: the last member may be freed by the scheduler). */
void rgroup_put(struct rgroup *g);

/* Set the limits (0 = none). The memory limit may be set below what is
 * promised already: nothing is taken back, but nothing more is promised
 * until the group is below it again. A new memory limit applies to every
 * rgroup_commit that starts after this returns (one already checking may
 * still land under the old one: rgroup.c); a new cap applies to every
 * charge from this return on, in a new period. -EINVAL for a cap above
 * RGROUP_CPU_CAP_MAX. */
int  rgroup_set_memory_limit(struct rgroup *g, uint64_t pages);
int  rgroup_set_cpu_cap(struct rgroup *g, uint32_t permille);

/* Memory: promise `pages` more to a member (0, or -ENOMEM over the limit;
 * one atomic step, like user_memory_commit), and take them back. */
int  rgroup_commit(struct rgroup *g, uint64_t pages);
void rgroup_uncommit(struct rgroup *g, uint64_t pages);

/* Members: a process joins when it is made, leaves when it is freed. */
void rgroup_member_join(struct rgroup *g);
void rgroup_member_leave(struct rgroup *g);

/* The scheduler: `ns` of CPU time a member's thread ran, at `now` - at
 * every switch and every tick (its run queue lock may be held: this takes
 * only the group's leaf lock, and only for a capped group). A capped
 * group whose share for the period is used up is marked throttled. */
void rgroup_charge(struct rgroup *g, uint64_t ns, uint64_t now);
/* Has the group used its share for this period? (One atomic load.) */
static inline bool rgroup_throttled(const struct rgroup *g)
{
    return g != NULL && __atomic_load_n(&g->throttled, __ATOMIC_ACQUIRE);
}

/* On the way back to user mode, a member of a throttled group: wait until
 * its next period (or a kill: the wait is killable). Interrupts on, no
 * lock held. */
void rgroup_wait_for_period(struct rgroup *g);

/* Disk traffic done for a member (block/block.c): two relaxed atomic
 * adds, no lock - callable from any thread context. */
void rgroup_charge_io(struct rgroup *g, uint64_t read_bytes, uint64_t written_bytes);

/* The power kit's estimate for a member (proc/process.c's round): one
 * relaxed atomic add, no lock. */
void rgroup_charge_energy(struct rgroup *g, uint64_t energy_uj);

/* A consistent copy of the numbers, for statistics and tests. */
struct rgroup_stats {
    uint64_t id;
    uint64_t memory_limit_pages, committed_pages;
    uint32_t cpu_cap_permille, members;
    uint64_t cpu_ns, capped_periods;
    uint64_t disk_read_bytes, disk_written_bytes;
    uint64_t energy_uj;                     /* ESTIMATE (the power kit)   */
};
void rgroup_get_stats(struct rgroup *g, struct rgroup_stats *out);

#endif
