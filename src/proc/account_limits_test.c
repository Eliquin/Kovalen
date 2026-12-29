/*
 * account_limits_test.c - each account's share of shared memory, the
 * terminals and the audio streams (K153, proc/account_limits.h).
 *
 * For each: one account uses up its share and gets the system-wide
 * cap's error; another account (and root) still gets one; and what a
 * program held comes back when it closes its handles, exits or crashes.
 * The programs are `syscalltest hold KIND MAX HOW`, run as the accounts
 * 1001-1003 (no such accounts need exist).
 */
#include <stdint.h>
#include "test/ktest.h"
#include "proc/account_limits.h"
#include "proc/cred.h"
#include "proc/object.h"
#include "proc/process.h"
#include "proc/shm.h"
#include "proc/terminal.h"
#include "drivers/audio/audio.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/format.h"

#define A 1001u
#define B 1002u
#define C 1003u

static struct process *start_as(uint32_t uid, const char *kind, const char *max,
                                const char *how)
{
    const char *argv[] = { "syscalltest", "hold", kind, max, how };
    struct cred cred = uid == UID_ROOT ? CRED_ROOT : (struct cred){ uid, GID_USERS, 0 };
    struct process *p;
    if (process_spawn_as(argv[0], argv, 5, NULL, "/", 0, &cred, &p) < 0)
        return NULL;
    return p;
}

/* Wait for p (at most 30 s; killed if it hangs) and release it: its exit
 * code, or -1. */
static int finish(struct process *p)
{
    if (p == NULL)
        return -1;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(30000)) < 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

static int run_as(uint32_t uid, const char *kind, const char *max, const char *how)
{
    return finish(start_as(uid, kind, max, how));
}

static void stop(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    finish(p);
}

/* Wait (up to 10 s) until `uid` holds exactly `want` of `r`. */
static bool usage_becomes(uint32_t uid, enum account_resource r, uint64_t want)
{
    uint64_t deadline = timer_deadline_ms(10000);
    while (account_usage(uid, r) != want) {
        if (timer_ticks() >= deadline)
            return false;
        thread_sleep_ms(10);
    }
    return true;
}

/* ------------------------------------------------------- the counting -- */

KTEST(account_limits_count_each_account_and_never_root)
{
    KCHECK_EQ(account_usage(A, ACCOUNT_TERMINALS), 0);
    for (unsigned i = 0; i < ACCOUNT_TERMINALS_MAX; i++)
        KCHECK(account_charge(A, ACCOUNT_TERMINALS, 1));
    KCHECK(!account_charge(A, ACCOUNT_TERMINALS, 1));          /* its share */
    KCHECK_EQ(account_usage(A, ACCOUNT_TERMINALS), ACCOUNT_TERMINALS_MAX);
    KCHECK(account_charge(B, ACCOUNT_TERMINALS, 1));           /* someone else */
    KCHECK(account_charge(A, ACCOUNT_AUDIO_STREAMS, 1));       /* another kind */
    for (unsigned i = 0; i < 100; i++)
        KCHECK(account_charge(UID_ROOT, ACCOUNT_TERMINALS, 1));    /* root */
    KCHECK_EQ(account_usage(UID_ROOT, ACCOUNT_TERMINALS), 0);
    KCHECK_EQ(account_limit(UID_ROOT, ACCOUNT_SHM_PAGES), UINT64_MAX);
    /* Too much at once is refused whole. */
    KCHECK(!account_charge(B, ACCOUNT_SHM_PAGES, account_limit(B, ACCOUNT_SHM_PAGES) + 1));
    KCHECK_EQ(account_usage(B, ACCOUNT_SHM_PAGES), 0);

    account_release(A, ACCOUNT_TERMINALS, 1);
    KCHECK(account_charge(A, ACCOUNT_TERMINALS, 1));           /* room for one */
    for (unsigned i = 0; i < ACCOUNT_TERMINALS_MAX; i++)
        account_release(A, ACCOUNT_TERMINALS, 1);
    account_release(A, ACCOUNT_AUDIO_STREAMS, 1);
    account_release(B, ACCOUNT_TERMINALS, 1);
    KCHECK_EQ(account_usage(A, ACCOUNT_TERMINALS), 0);
    KCHECK_EQ(account_usage(A, ACCOUNT_AUDIO_STREAMS), 0);
    KCHECK_EQ(account_usage(B, ACCOUNT_TERMINALS), 0);

    /* The table of accounts: when it is full the next account is refused,
     * until one has given back everything. */
    unsigned taken = 0;
    while (taken < ACCOUNT_LIMIT_SLOTS + 1 &&
           account_charge(60000 + taken, ACCOUNT_AUDIO_STREAMS, 1))
        taken++;
    KCHECK(taken >= 1 && taken <= ACCOUNT_LIMIT_SLOTS);
    KCHECK(!account_charge(60000 + taken, ACCOUNT_AUDIO_STREAMS, 1));
    account_release(60000, ACCOUNT_AUDIO_STREAMS, 1);
    KCHECK(account_charge(60000 + taken, ACCOUNT_AUDIO_STREAMS, 1));
    account_release(60000 + taken, ACCOUNT_AUDIO_STREAMS, 1);
    for (unsigned i = 1; i < taken; i++)
        account_release(60000 + i, ACCOUNT_AUDIO_STREAMS, 1);
}

/* ---------------------------------------------------- shared memory -- */

KTEST(shared_memory_one_account_takes_only_its_share)
{
    uint64_t limit = account_limit(A, ACCOUNT_SHM_PAGES);
    size_t chunk = SHM_MAX_BYTES / PAGE_SIZE;
    size_t count = (size_t)(limit / chunk) + 2;
    struct shm **held = kzalloc(count * sizeof *held);
    KCHECK(held != NULL);
    if (held == NULL)
        return;
    struct cred saved = cred_set_current((struct cred){ A, GID_USERS, 0 });
    size_t n = 0;
    uint64_t used = 0;
    int err = 0;
    while (used < limit && n < count) {
        size_t pages = limit - used < chunk ? (size_t)(limit - used) : chunk;
        held[n] = shm_create(pages * PAGE_SIZE, &err);
        if (held[n] == NULL)
            break;
        used += pages;
        n++;
    }
    KCHECK_EQ(used, limit);
    KCHECK_EQ(account_usage(A, ACCOUNT_SHM_PAGES), limit);
    struct shm *one = shm_create(PAGE_SIZE, &err);
    KCHECK(one == NULL);
    KCHECK_EQ(err, -ENOMEM);                    /* the system-wide cap's error */

    cred_set_current((struct cred){ B, GID_USERS, 0 });
    one = shm_create(PAGE_SIZE, &err);          /* someone else: fine */
    KCHECK(one != NULL);
    KCHECK_EQ(account_usage(B, ACCOUNT_SHM_PAGES), 1);
    if (one != NULL)
        kobject_put(&one->object);
    KCHECK_EQ(account_usage(B, ACCOUNT_SHM_PAGES), 0);
    cred_set_current(saved);

    for (size_t i = 0; i < n; i++)
        kobject_put(&held[i]->object);
    kfree(held);
    KCHECK_EQ(account_usage(A, ACCOUNT_SHM_PAGES), 0);
}

KTEST(shared_memory_count_returns_when_a_program_ends)
{
    /* Closed, held at the exit, held at a crash: all given back. */
    KCHECK_EQ(run_as(A, "shm", "4", "close"), 4);
    KCHECK(usage_becomes(A, ACCOUNT_SHM_PAGES, 0));
    KCHECK_EQ(run_as(A, "shm", "4", "exit"), 4);
    KCHECK(usage_becomes(A, ACCOUNT_SHM_PAGES, 0));
    run_as(A, "shm", "4", "crash");
    KCHECK(usage_becomes(A, ACCOUNT_SHM_PAGES, 0));
    /* Held while it runs, back when it is ended. */
    struct process *p = start_as(A, "shm", "3", "wait");
    KCHECK(usage_becomes(A, ACCOUNT_SHM_PAGES, 3 * (1024 * 1024 / PAGE_SIZE)));
    stop(p);
    KCHECK(usage_becomes(A, ACCOUNT_SHM_PAGES, 0));
}

/* -------------------------------------------------------- terminals -- */

KTEST(terminals_one_account_takes_only_its_share_and_root_keeps_one)
{
    unsigned all, others;
    terminal_counts(&all, &others);
    KCHECK_EQ(others, 0);
    /* A takes its share and keeps it; a second program of A gets none. */
    struct process *a = start_as(A, "terminal", "16", "wait");
    KCHECK(usage_becomes(A, ACCOUNT_TERMINALS, ACCOUNT_TERMINALS_MAX));
    KCHECK_EQ(run_as(A, "terminal", "16", "exit"), 0);
    /* B gets the rest but root's reserve. */
    unsigned for_b = TERMINALS_MAX - TERMINALS_ROOT_RESERVE - ACCOUNT_TERMINALS_MAX;
    struct process *b = start_as(B, "terminal", "16", "wait");
    KCHECK(usage_becomes(B, ACCOUNT_TERMINALS, for_b));
    /* Now C gets none - and root still gets one. */
    KCHECK_EQ(run_as(C, "terminal", "16", "exit"), 0);
    terminal_counts(&all, &others);
    KCHECK_EQ(others, TERMINALS_MAX - TERMINALS_ROOT_RESERVE);
    KCHECK(run_as(UID_ROOT, "terminal", "1", "close") == 1);

    /* Ended: everything back. */
    stop(a);
    stop(b);
    KCHECK(usage_becomes(A, ACCOUNT_TERMINALS, 0));
    KCHECK(usage_becomes(B, ACCOUNT_TERMINALS, 0));
    /* A crash gives them back too. */
    run_as(A, "terminal", "2", "crash");
    KCHECK(usage_becomes(A, ACCOUNT_TERMINALS, 0));
    uint64_t deadline = timer_deadline_ms(10000);
    do {
        terminal_counts(&all, &others);
        if (others == 0)
            break;
        thread_sleep_ms(10);
    } while (timer_ticks() < deadline);
    KCHECK_EQ(others, 0);
}

/* ---------------------------------------------------- audio streams -- */

KTEST(audio_streams_one_account_takes_only_its_share)
{
    unsigned streams = audio_stream_count();
    size_t programs = audio_list_programs(NULL, 0);
    char per_program[8];
    ksnprintf(per_program, sizeof per_program, "%u", AUDIO_STREAMS_PER_PROGRAM);
    /* Two programs of A hold 16 streams: A's share. */
    struct process *a1 = start_as(A, "audio", per_program, "wait");
    KCHECK(usage_becomes(A, ACCOUNT_AUDIO_STREAMS, AUDIO_STREAMS_PER_PROGRAM));
    struct process *a2 = start_as(A, "audio", per_program, "wait");
    KCHECK(usage_becomes(A, ACCOUNT_AUDIO_STREAMS, 2 * AUDIO_STREAMS_PER_PROGRAM));
    KCHECK_EQ(ACCOUNT_AUDIO_STREAMS_MAX, 2 * AUDIO_STREAMS_PER_PROGRAM);
    /* A third program of A gets none (-ENFILE); one of B gets its 8. */
    KCHECK_EQ(run_as(A, "audio", per_program, "close"), 0);
    KCHECK_EQ(run_as(B, "audio", per_program, "close"), (int)AUDIO_STREAMS_PER_PROGRAM);
    KCHECK(usage_becomes(B, ACCOUNT_AUDIO_STREAMS, 0));

    stop(a1);
    stop(a2);
    KCHECK(usage_becomes(A, ACCOUNT_AUDIO_STREAMS, 0));
    KCHECK_EQ(run_as(A, "audio", "3", "exit"), 3);
    KCHECK(usage_becomes(A, ACCOUNT_AUDIO_STREAMS, 0));
    run_as(A, "audio", "3", "crash");
    KCHECK(usage_becomes(A, ACCOUNT_AUDIO_STREAMS, 0));
    /* The mixer lets go of the ended programs' records and faded streams
     * a little later: wait, so the next test starts from the same place. */
    uint64_t deadline = timer_deadline_ms(10000);
    while ((audio_stream_count() != streams || audio_list_programs(NULL, 0) != programs) &&
           timer_ticks() < deadline)
        thread_sleep_ms(10);
    KCHECK_EQ(audio_stream_count(), streams);
    KCHECK_EQ(audio_list_programs(NULL, 0), programs);
}

/* Audit 7, K972: an agent's shared memory, all its objects together, is
 * at most 1/SHM_AGENT_SHARE_DIVISOR of its person's share - the rest stays
 * for the person's own windows, which draw from the same share. */
KTEST(shared_memory_an_agent_takes_only_its_part_of_the_persons_share)
{
    uint64_t limit = account_limit(A, ACCOUNT_SHM_PAGES);
    size_t part = (size_t)(limit / SHM_AGENT_SHARE_DIVISOR);
    size_t chunk = SHM_MAX_BYTES / PAGE_SIZE;
    size_t count = part / chunk + 2;
    struct shm **held = kzalloc(count * sizeof *held);
    KCHECK(held != NULL);
    if (held == NULL)
        return;
    const uint32_t agent = 4321;
    struct cred saved = cred_set_current((struct cred){ A, GID_USERS, agent });
    size_t n = 0, used = 0;
    int err = 0;
    while (used < part && n < count) {
        size_t pages = part - used < chunk ? part - used : chunk;
        held[n] = shm_create(pages * PAGE_SIZE, &err);
        if (held[n] == NULL)
            break;
        used += pages;
        n++;
    }
    KCHECK_EQ(used, part);
    KCHECK_EQ(shm_agent_pages(agent), part);
    struct shm *one = shm_create(PAGE_SIZE, &err);
    KCHECK(one == NULL);                        /* its part is used */
    KCHECK_EQ(err, -ENOMEM);
    KCHECK_EQ(account_usage(A, ACCOUNT_SHM_PAGES), part);   /* the refusal took nothing */
    /* The person: still has the rest. */
    cred_set_current((struct cred){ A, GID_USERS, 0 });
    one = shm_create(PAGE_SIZE, &err);
    KCHECK(one != NULL);
    if (one != NULL)
        kobject_put(&one->object);
    cred_set_current(saved);
    for (size_t i = 0; i < n; i++)
        kobject_put(&held[i]->object);
    kfree(held);
    KCHECK_EQ(shm_agent_pages(agent), 0);
    KCHECK_EQ(account_usage(A, ACCOUNT_SHM_PAGES), 0);
}
