/*
 * memory_band_test.c - memory bands, the front app and SIGMEMORY (K835;
 * abi/process.h MEMORY BANDS).
 *
 * When RAM runs out, the program ended is picked from the last band to
 * the first (background, the person's other programs, the front app),
 * the biggest in a band first, never a service; before that, every
 * program but the services is sent SIGMEMORY, which does nothing unless
 * the program asks for it. These tests call the picker and the band
 * rules directly with small "spin sleep" programs under an account no
 * other test uses, so the rest of the test machine is never a candidate;
 * the system call's own argument and screen-owner rules are checked from
 * user space in syscalltest (test_memory_bands).
 */
#include "test/ktest.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/signal.h"
#include "security/agents.h"
#include "abi/process.h"
#include "abi/signal.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "lib/errno.h"
#include "lib/string.h"

/* The account the programs here run as: no other test's. */
#define BAND_UID (UID_USER + 41)

static struct process *start_as(uint32_t uid, uint32_t agent)
{
    struct cred cred = { uid, GID_USERS, 0 };
    const char *argv[] = { "spin", "sleep" };
    struct process *p;
    /* A program is its parent's agent whatever a cred says: an agent's
     * program is started as one (process_spawn_agent). */
    int err = agent != 0
        ? process_spawn_agent(argv[0], argv, 2, NULL, "/", 0, &cred, NULL, NULL, NULL, agent, &p)
        : process_spawn_as(argv[0], argv, 2, NULL, "/", 0, &cred, &p);
    if (err < 0)
        return NULL;
    return p;
}

static void stop(struct process *p)
{
    if (p == NULL)
        return;
    int code;
    process_kill(p);
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
}

/* A stand-in for the program that touched memory, or the caller of
 * PROCESS_MEMORY_BAND: the picker and the band rules read only its
 * account (and pid, never 0 here). */
static struct process *stand_in(uint32_t uid, uint32_t agent)
{
    static struct process fake;
    memset(&fake, 0, sizeof fake);
    fake.pid = 0x7fff0000;
    fake.cred = (struct cred){ uid, GID_USERS, agent };
    return &fake;
}

/*
 * The last band goes first even when it is the smallest, and the front
 * app goes last; the services' band is never picked.
 */
KTEST(out_of_memory_ends_the_background_band_first_and_the_front_app_last)
{
    struct process *a = start_as(BAND_UID, 0);
    struct process *b = start_as(BAND_UID, 0);
    struct process *c = start_as(BAND_UID, 0);
    KCHECK(a != NULL && b != NULL && c != NULL);
    struct process *toucher = stand_in(BAND_UID, 0);
    int64_t front_before = process_front();

    /* b in the background: picked, whatever its size. */
    int moved = process_set_memory_band(toucher, process_pid(b), MEMORY_BAND_BACKGROUND);
    struct process *first = process_pick_out_of_memory_victim(toucher);
    /* b back among the apps, c in front: c is never picked while a or b
     * can be. */
    int back = process_set_memory_band(toucher, process_pid(b), MEMORY_BAND_APPS);
    process_set_front(process_pid(c));
    unsigned c_band = process_memory_band(c);
    struct process *second = process_pick_out_of_memory_victim(toucher);
    process_set_front(front_before);
    unsigned c_after = process_memory_band(c);

    bool first_b = first == b, second_not_c = second != NULL && second != c;
    if (first != NULL)
        process_put(first);
    if (second != NULL)
        process_put(second);
    stop(a);
    stop(b);
    stop(c);
    KCHECK_EQ(moved, 0);
    KCHECK(first_b);
    KCHECK_EQ(back, 0);
    KCHECK_EQ(c_band, MEMORY_BAND_FRONT);
    KCHECK(second_not_c);
    KCHECK_EQ(c_after, MEMORY_BAND_APPS);
    /* Process 1 is a service: never a candidate, even for root. */
    struct process *init = process_init_get();
    if (init != NULL) {
        unsigned init_band = process_memory_band(init);
        process_put(init);
        KCHECK_EQ(init_band, MEMORY_BAND_SYSTEM);
    }
}

/*
 * PROCESS_MEMORY_BAND's rules: its owner or root; an agent only lowers
 * (into BACKGROUND), never raises; SYSTEM and FRONT can't be asked for;
 * a service's band never changes. Agents start in the background band.
 */
KTEST(memory_bands_follow_their_owner_and_agents_only_lower_them)
{
    /* An agent belongs to a real account: the test account (the picker
     * is not called here, so its other programs don't matter). */
    uint32_t agent = 0;
    KCHECK_EQ(agent_create("ktband", UID_USER, UID_ROOT, &agent), 0);
    struct process *p = start_as(UID_USER, 0);
    struct process *by_agent = start_as(UID_USER, agent);
    int64_t pid = p != NULL ? process_pid(p) : 0;

    int stranger = process_set_memory_band(stand_in(UID_USER + 1, 0), pid, MEMORY_BAND_BACKGROUND);
    int as_system = process_set_memory_band(stand_in(UID_USER, 0), pid, MEMORY_BAND_SYSTEM);
    int as_front = process_set_memory_band(stand_in(UID_USER, 0), pid, MEMORY_BAND_FRONT);
    int lower = process_set_memory_band(stand_in(UID_USER, agent), pid, MEMORY_BAND_BACKGROUND);
    unsigned lowered = p != NULL ? process_memory_band(p) : 99;
    int raise = process_set_memory_band(stand_in(UID_USER, agent), pid, MEMORY_BAND_APPS);
    int person = process_set_memory_band(stand_in(UID_USER, 0), pid, MEMORY_BAND_APPS);
    unsigned raised = p != NULL ? process_memory_band(p) : 99;
    int root = process_set_memory_band(stand_in(UID_ROOT, 0), pid, MEMORY_BAND_BACKGROUND);
    int missing = process_set_memory_band(stand_in(UID_ROOT, 0), 0x7ffffff0, MEMORY_BAND_APPS);
    int service = process_set_memory_band(stand_in(UID_ROOT, 0), 1, MEMORY_BAND_BACKGROUND);
    unsigned agent_band = by_agent != NULL ? process_memory_band(by_agent) : 99;
    stop(p);
    stop(by_agent);
    agent_remove(agent, UID_ROOT);

    KCHECK(p != NULL && by_agent != NULL);
    KCHECK_EQ(stranger, -EPERM);
    KCHECK_EQ(as_system, -EINVAL);
    KCHECK_EQ(as_front, -EINVAL);
    KCHECK_EQ(lower, 0);
    KCHECK_EQ(lowered, MEMORY_BAND_BACKGROUND);
    KCHECK_EQ(raise, -EACCES);
    KCHECK_EQ(person, 0);
    KCHECK_EQ(raised, MEMORY_BAND_APPS);
    KCHECK_EQ(root, 0);
    KCHECK_EQ(missing, -ESRCH);
    KCHECK_EQ(service, -EPERM);
    KCHECK_EQ(agent_band, MEMORY_BAND_BACKGROUND);
}

/*
 * The notice: SIGMEMORY is ignored unless asked for (the program goes on),
 * and it goes out at most once in 2 s.
 */
KTEST(the_memory_notice_is_ignored_by_default_and_sent_at_most_every_two_seconds)
{
    struct process *p = start_as(BAND_UID, 0);
    KCHECK(p != NULL);
    bool sent = process_memory_notice();
    if (!sent) {                        /* one went out just before */
        thread_sleep_ms(2100);
        sent = process_memory_notice();
    }
    bool again = process_memory_notice();
    thread_sleep_ms(200);
    bool alive = p->state == PROCESS_ALIVE;
    stop(p);
    KCHECK(signal_default_ignores(SIGMEMORY));
    KCHECK(sent);
    KCHECK(!again);
    KCHECK(alive);
}
