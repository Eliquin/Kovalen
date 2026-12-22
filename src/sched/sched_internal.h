/*
 * sched_internal.h - what sched.c shares with sched_report.c, and nothing
 * else may use. sched.c is the scheduler itself (run queues, switching,
 * waits, threads' lives); sched_report.c only READS its state for
 * statistics and snapshots, under the same locks and the same rules
 * (sched.c, "THE LOCKS, AND THEIR ORDER"). Split in G2 (December 2026)
 * on the outside review's advice, so the scheduler file holds only the
 * code its invariants are about.
 */
#ifndef SCHED_SCHED_INTERNAL_H
#define SCHED_SCHED_INTERNAL_H

#include <stdint.h>
#include <stdbool.h>
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "lib/list.h"
#include "arch/x86_64/percpu.h"

#define NS_PER_MS ((uint64_t)1000000)

struct run_queue {
    struct spinlock  lock;
    uint32_t         index;                 /* = its CPU's index            */
    struct list_node levels[SCHED_PRIORITY_LEVELS];
    uint64_t         level_pass[SCHED_PRIORITY_LEVELS];
    uint64_t         pass_now;              /* the pass of the last turn given */
    /* Written under the lock, read without it as hints by other CPUs. */
    volatile uint32_t ready;                /* threads in `levels`          */
    volatile uint32_t ready_weight;         /* sum of their weights          */
    volatile uint32_t running_weight;       /* the running thread's (0: idle) */
    uint32_t         balance_countdown;
    volatile uint64_t last_tick_ns;         /* its last tick (0: none yet)  */

    /* CPU time ("CPU TIME" above): under the lock, inside acct_seq. */
    volatile uint32_t acct_seq;
    uint64_t         switched_at_ns;        /* when `current` began its turn */
    uint64_t         busy_ns, idle_ns;      /* charged so far                */
    uint64_t         online_ns;             /* when it began scheduling      */

    /* The timer list: BLOCKED threads with a deadline that blocked on this
     * CPU, sorted by deadline (sleep_node). Under wait_lock. */
    struct list_node sleepers;
    volatile uint64_t next_wake_ns;         /* the front's deadline, or MAX  */

    uint64_t         stolen, pulled;        /* taken from here by others     */
} __attribute__((aligned(64)));


extern struct run_queue sched_run_queues[MAX_CPUS];
extern struct spinlock sched_wait_lock;       /* sched.c, "THE LOCKS"            */
extern struct spinlock sched_threads_lock;
extern struct list_node sched_all_threads;    /* threads_lock                    */
extern uint64_t sched_thread_count;           /* threads_lock                    */
extern uint64_t sched_context_switches;       /* atomic                          */
extern uint64_t sched_descriptors_live;       /* atomic                          */
extern uint64_t sched_descriptors_dead;       /* atomic                          */
extern volatile bool sched_running;           /* has sched_init() run?           */

/* The stride arithmetic between the levels (sched.c, "SHARING BETWEEN
 * THE LEVELS") as pure functions: sched.c's run queues use exactly these,
 * and sched_cpu_test.c runs them on a model queue, so a property of the
 * rule is checked without depending on timing (K453). */
uint64_t sched_stride_charge(uint8_t level, uint64_t ran_ns);
uint64_t sched_join_pass(uint64_t pass_now, uint8_t running_level, uint64_t running_pass,
                         uint64_t ran_ns);
int sched_stride_pick(const uint64_t pass[SCHED_PRIORITY_LEVELS], uint32_t ready);

static inline uint64_t cpu_bit(uint32_t index)
{
    return 1ull << index;
}

static inline struct run_queue *rq_of(uint32_t index)
{
    return &sched_run_queues[index];
}

/* The load of a CPU: the weights of what it runs and what waits there. */
static inline uint32_t rq_load(const struct run_queue *rq)
{
    return __atomic_load_n(&rq->ready_weight, __ATOMIC_RELAXED) +
           __atomic_load_n(&rq->running_weight, __ATOMIC_RELAXED);
}

#endif
