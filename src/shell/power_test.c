/*
 * power_test.c - the shutdown's state machine (shell/power.c, audit 13),
 * run for real with its ends replaced (power_test_install): no phase
 * touches the disks or the programs unless the test says so, and the
 * power never goes.
 *
 *   - requests from every path at once make ONE save and one end;
 *   - the console's `shutdown` during a running one joins it (and the
 *     shell takes no commands, kernel disk work is refused);
 *   - initk's answer is read: a refusal means the kernel saves at once;
 *   - urgent: initk is told, waited for briefly - also when a normal
 *     shutdown was already waiting for it;
 *   - a save that hangs ends at its deadline, once;
 *   - the WORK phase waits for kernel disk work, bounded;
 *   - no program starts once the save has begun;
 *   - the shutdown stops every program, past the old 128;
 *   - a switch-off that hangs ends at "safe to turn off", once, with the
 *     HPET NMI watchdog stopped (review r1) - after a normal save and
 *     after the deadline;
 *   - an urgent switch-off turns a restart on its way into a switch-off,
 *     also when initk asks for the restart afterwards (review r1).
 */
#include "test/ktest.h"
#include "shell/power.h"
#include "shell/jobs.h"
#include "shell/shell.h"
#include "fs/diskman.h"
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/sensors/hpet_nmi.h"
#include "abi/init.h"
#include "abi/syscall.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"

/* ---- the replaced ends ---------------------------------------------------------- */

static uint32_t offs, offs_by_deadline, programs_entered;
static unsigned off_action;
static volatile bool block_programs;        /* PROGRAMS waits while true */
static uint64_t storage_at, released_at;

static void count_off(unsigned action, bool by_deadline)
{
    __atomic_add_fetch(&offs, 1, __ATOMIC_ACQ_REL);
    if (by_deadline)
        __atomic_add_fetch(&offs_by_deadline, 1, __ATOMIC_ACQ_REL);
    off_action = action;
}

static void fake_programs(unsigned action)
{
    (void)action;
    __atomic_add_fetch(&programs_entered, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&block_programs, __ATOMIC_ACQUIRE))
        thread_sleep_ms(5);
}

static void nothing(unsigned action)
{
    (void)action;
}

static void note_storage(unsigned action)
{
    (void)action;
    storage_at = timer_uptime_ms();
}

/* Every phase replaced; no initk (unless the test gives one). */
static struct power_test_hooks fake(void)
{
    struct power_test_hooks h;
    memset(&h, 0, sizeof h);
    for (int p = POWER_PHASE_PROGRAMS; p <= POWER_PHASE_HOLD; p++)
        h.phase[p] = nothing;
    h.phase[POWER_PHASE_PROGRAMS] = fake_programs;
    h.off = count_off;
    h.use_init = true;                  /* h.init NULL: no initk */
    return h;
}

static bool start(const struct power_test_hooks *h)
{
    offs = offs_by_deadline = programs_entered = 0;
    off_action = 0;
    block_programs = false;
    storage_at = released_at = 0;
    return power_test_install(h);
}

/* Wait until the end came `n` times (or `ms`). */
static bool wait_offs(uint32_t n, uint64_t ms)
{
    uint64_t until = timer_uptime_ms() + ms;
    while (__atomic_load_n(&offs, __ATOMIC_ACQUIRE) < n && timer_uptime_ms() < until)
        thread_sleep_ms(5);
    return __atomic_load_n(&offs, __ATOMIC_ACQUIRE) >= n;
}

static bool wait_saves(uint32_t n, uint64_t ms)
{
    uint64_t until = timer_uptime_ms() + ms;
    while (power_test_saves() < n && timer_uptime_ms() < until)
        thread_sleep_ms(5);
    return power_test_saves() >= n;
}

/* The fake PROGRAMS phase entered `n` times (the save counts itself a
 * little before it gets there: on another CPU that is a real gap). */
static bool wait_programs(uint32_t n, uint64_t ms)
{
    uint64_t until = timer_uptime_ms() + ms;
    while (__atomic_load_n(&programs_entered, __ATOMIC_ACQUIRE) < n &&
           timer_uptime_ms() < until)
        thread_sleep_ms(5);
    return __atomic_load_n(&programs_entered, __ATOMIC_ACQUIRE) == n;
}

/* ---- a fake initk --------------------------------------------------------------- */

static struct port *init_port;
static int init_answer;                 /* what it answers */
static bool init_acts;                  /* and then calls power_request */
static uint32_t init_asked, init_asked_urgent;
static volatile bool init_stop;

static int fake_initk(void *argument)
{
    (void)argument;
    while (!__atomic_load_n(&init_stop, __ATOMIC_ACQUIRE)) {
        struct port_message *m = NULL;
        if (port_receive(init_port, &m, timer_deadline_ms(20)) != 0)
            continue;
        struct init_request rq;
        memset(&rq, 0, sizeof rq);
        memcpy(&rq, m->data, m->size < sizeof rq ? m->size : sizeof rq);
        __atomic_add_fetch(&init_asked, 1, __ATOMIC_ACQ_REL);
        if (rq.arg & INIT_POWER_URGENT)
            __atomic_add_fetch(&init_asked_urgent, 1, __ATOMIC_ACQ_REL);
        if (m->attached != NULL) {
            struct init_reply reply;
            memset(&reply, 0, sizeof reply);
            reply.result = init_answer;
            reply.op = rq.op;
            port_send(port_from_object(m->attached), &reply, sizeof reply, 0, NULL, 0);
        }
        port_message_free(m);
        if (init_acts && init_answer == 0) {
            thread_sleep_ms(100);       /* the services stopping */
            power_request(rq.arg & ~INIT_POWER_URGENT);
        }
    }
    return 0;
}

static struct thread *start_initk(int answer, bool acts)
{
    init_port = port_create();
    if (init_port == NULL)
        return NULL;
    init_answer = answer;
    init_acts = acts;
    init_asked = init_asked_urgent = 0;
    init_stop = false;
    struct thread *t = thread_create("fake initk", fake_initk, NULL);
    if (t == NULL) {
        kobject_put(&init_port->object);
        init_port = NULL;
    }
    return t;
}

static void stop_initk(struct thread *t)
{
    if (t == NULL)
        return;
    __atomic_store_n(&init_stop, true, __ATOMIC_RELEASE);
    thread_join(t);
    kobject_put(&init_port->object);
    init_port = NULL;
}

/* ---- the tests ------------------------------------------------------------------ */

static int request_thread(void *argument)
{
    uintptr_t kind = (uintptr_t)argument;
    if (kind == 0)
        return power_request(POWER_OFF);
    return power_request_clean(POWER_OFF, NULL, kind == 2);
}

KTEST(shutdown_requests_from_every_path_at_once_make_one_save)
{
    struct power_test_hooks h = fake();
    KCHECK(start(&h));
    block_programs = true;              /* the window wide open */
    struct thread *t[6];
    for (int i = 0; i < 6; i++)
        t[i] = thread_create("power request", request_thread, (void *)(uintptr_t)(i % 3));
    thread_sleep_ms(200);
    power_from_console(POWER_OFF);      /* joins (returns in the tests) */
    int ok = 0;
    bool made = true;
    block_programs = false;
    for (int i = 0; i < 6; i++) {
        if (t[i] == NULL) {
            made = false;
            continue;
        }
        if (thread_join(t[i]) == 0)
            ok++;
    }
    bool ended = wait_offs(1, 5000);
    thread_sleep_ms(100);               /* a second end would come now */
    uint32_t saves = power_test_saves(), ends = offs, entered = programs_entered;
    KCHECK(power_test_install(NULL));
    KCHECK(made);
    KCHECK(ended);
    KCHECK_EQ(saves, 1);
    KCHECK_EQ(entered, 1);
    KCHECK_EQ(ends, 1);
    KCHECK(ok >= 1 && ok <= 2);         /* one save claim, maybe one clean claim */
}

KTEST(a_console_shutdown_during_a_running_one_joins_it)
{
    struct power_test_hooks h = fake();
    KCHECK(start(&h));
    block_programs = true;
    int asked = power_request(POWER_OFF);
    bool saving = wait_saves(1, 2000) && wait_programs(1, 2000);
    char said[256], refused[160], disk_reply[96];
    kprintf_capture(said, sizeof said);
    power_from_console(POWER_RESTART);
    kprintf_capture(refused, sizeof refused);
    char line[] = "echo hello";
    shell_execute(line);
    kprintf_capture(NULL, 0);
    int hold = power_hold("ktest");
    struct disk_request rq;
    memset(&rq, 0, sizeof rq);
    rq.op = DISK_OP_CHECK;
    strlcpy(rq.disk, "ram0", sizeof rq.disk);
    struct cred root = CRED_ROOT;
    uint64_t id;
    int disk = diskman_start(&rq, &root, &id, disk_reply, sizeof disk_reply);
    struct power_state st;
    power_state_get(&st);
    block_programs = false;
    bool ended = wait_offs(1, 5000);
    thread_sleep_ms(100);
    uint32_t saves = power_test_saves(), ends = offs;
    unsigned how = off_action;
    power_release(hold);
    KCHECK(power_test_install(NULL));
    KCHECK_EQ(asked, 0);
    KCHECK(saving);
    KCHECK(strstr(said, "A shutdown is already on its way (asked for by the program in "
                        "front; now: stopping programs). Your restart is not done instead.")
           != NULL);
    KCHECK(strstr(refused, "The computer is shutting down (now: stopping programs): no "
                           "commands are taken any more.") != NULL);
    KCHECK(strstr(refused, "hello") == NULL);
    KCHECK_EQ(hold, -EBUSY);
    KCHECK_EQ(disk, -EBUSY);
    KCHECK_STR_EQ(disk_reply, "The computer is shutting down: no disk changes now.");
    KCHECK_EQ(st.phase, POWER_PHASE_PROGRAMS);
    KCHECK_EQ(st.action, POWER_OFF);
    KCHECK(ended);
    KCHECK_EQ(saves, 1);
    KCHECK_EQ(ends, 1);
    KCHECK_EQ(how, POWER_OFF);          /* the one on its way, not the console's */
}

KTEST(a_console_shutdown_reads_initk_answer)
{
    /* A refusal: the kernel saves at once, not after the grace. */
    struct thread *initk = start_initk(-EPERM, false);
    KCHECK(initk != NULL);
    struct power_test_hooks h = fake();
    h.init = init_port;
    h.grace_ms = 60000;
    bool started = start(&h);
    uint64_t t0 = timer_uptime_ms();
    power_from_console(POWER_OFF);      /* saves in this thread (tests: returns) */
    uint64_t refused_ms = timer_uptime_ms() - t0;
    uint32_t refused_saves = power_test_saves(), refused_ends = offs;
    uint32_t asked = init_asked;
    KCHECK(power_test_install(NULL));
    stop_initk(initk);

    /* Yes, and it does it: initk's INIT_POWER saves, the console's
     * request (still waiting) does not save again. */
    initk = start_initk(0, true);
    KCHECK(initk != NULL);
    h.init = init_port;
    KCHECK(start(&h));
    t0 = timer_uptime_ms();
    power_from_console(POWER_OFF);      /* returns once initk took it over */
    bool ended = wait_offs(1, 5000);
    uint64_t accepted_ms = timer_uptime_ms() - t0;
    thread_sleep_ms(100);
    uint32_t saves = power_test_saves(), ends = offs;
    struct power_state st;
    power_state_get(&st);
    KCHECK(power_test_install(NULL));
    stop_initk(initk);

    KCHECK(started);
    KCHECK_EQ(asked, 1);
    KCHECK(refused_ms < 3000);
    KCHECK_EQ(refused_saves, 1);
    KCHECK_EQ(refused_ends, 1);
    KCHECK(ended);
    KCHECK(accepted_ms < 3000);
    KCHECK_EQ(saves, 1);
    KCHECK_EQ(ends, 1);
    KCHECK_STR_EQ(st.asked_by, "the kernel console");
}

KTEST(an_urgent_shutdown_waits_for_initk_only_briefly)
{
    /* initk says yes and never acts (a service ignoring SIGTERM). */
    struct thread *initk = start_initk(0, false);
    KCHECK(initk != NULL);
    struct power_test_hooks h = fake();
    h.init = init_port;
    h.grace_ms = 60000;
    h.urgent_grace_ms = 600;
    bool started = start(&h);
    uint64_t t0 = timer_uptime_ms();
    int asked = power_request_clean(POWER_OFF, "Battery empty: shutting down...", true);
    bool ended = wait_offs(1, 5000);
    uint64_t urgent_ms = timer_uptime_ms() - t0;
    uint32_t told_urgent = init_asked_urgent;
    KCHECK(power_test_install(NULL));

    /* A normal one waiting for initk, then the battery runs out: it
     * becomes urgent, initk is told, and the kernel saves soon. */
    h.init = init_port;
    KCHECK(start(&h));
    init_asked = init_asked_urgent = 0;
    t0 = timer_uptime_ms();
    int normal = power_request_clean(POWER_OFF, NULL, false);
    thread_sleep_ms(200);
    bool early = offs == 0;
    int later = power_request_clean(POWER_OFF, NULL, true);
    bool hurried = wait_offs(1, 5000);
    uint64_t hurried_ms = timer_uptime_ms() - t0;
    uint32_t asks = init_asked, urgent_asks = init_asked_urgent;
    struct power_state st;
    power_state_get(&st);
    KCHECK(power_test_install(NULL));
    stop_initk(initk);

    KCHECK(started);
    KCHECK_EQ(asked, 0);
    KCHECK(ended);
    KCHECK(urgent_ms >= 500 && urgent_ms < 3000);
    KCHECK_EQ(told_urgent, 1);
    KCHECK_EQ(normal, 0);
    KCHECK(early);
    KCHECK_EQ(later, -EBUSY);
    KCHECK(hurried);
    KCHECK(hurried_ms < 3000);
    KCHECK_EQ(asks, 2);
    KCHECK_EQ(urgent_asks, 1);
    KCHECK(st.urgent);
}

KTEST(a_hung_shutdown_ends_at_its_deadline_once)
{
    struct power_test_hooks h = fake();
    h.save_limit_ms = 700;
    KCHECK(start(&h));
    block_programs = true;              /* a phase that never ends */
    uint64_t t0 = timer_uptime_ms();
    int asked = power_request(POWER_RESTART);
    bool ended = wait_offs(1, 5000);
    uint64_t took = timer_uptime_ms() - t0;
    uint32_t by_deadline = offs_by_deadline;
    unsigned how = off_action;
    block_programs = false;             /* it comes back after all... */
    thread_sleep_ms(300);
    uint32_t ends = offs;               /* ...and ends nothing twice */
    KCHECK(power_test_install(NULL));
    KCHECK_EQ(asked, 0);
    KCHECK(ended);
    KCHECK(took >= 650 && took < 3000);
    KCHECK_EQ(by_deadline, 1);
    KCHECK_EQ(how, POWER_RESTART);
    KCHECK_EQ(ends, 1);
}

static int release_later(void *argument)
{
    thread_sleep_ms(300);
    released_at = timer_uptime_ms();
    power_release((int)(uintptr_t)argument);
    return 0;
}

KTEST(the_shutdown_waits_for_kernel_disk_work_bounded)
{
    struct power_test_hooks h = fake();
    h.phase[POWER_PHASE_WORK] = NULL;   /* the real one */
    h.phase[POWER_PHASE_STORAGE] = note_storage;
    h.work_ms = 5000;
    KCHECK(start(&h));
    int hold = power_hold("ktest disk work");
    struct thread *t = hold >= 0 ? thread_create("release", release_later,
                                                 (void *)(uintptr_t)hold) : NULL;
    int asked = power_request(POWER_OFF);
    bool ended = wait_offs(1, 8000);
    if (t != NULL)
        thread_join(t);
    uint64_t waited = storage_at, released = released_at;
    KCHECK(power_test_install(NULL));

    /* Work that never ends: the shutdown goes on after the budget. */
    h.work_ms = 400;
    KCHECK(start(&h));
    int stuck = power_hold("ktest stuck work");
    uint64_t t0 = timer_uptime_ms();
    int again = power_request(POWER_OFF);
    bool gone_on = wait_offs(1, 5000);
    uint64_t after = storage_at - t0;
    power_release(stuck);
    KCHECK(power_test_install(NULL));

    KCHECK(hold >= 0);
    KCHECK(t != NULL);
    KCHECK_EQ(asked, 0);
    KCHECK(ended);
    KCHECK(released != 0 && waited >= released);    /* not before the work ended */
    KCHECK(stuck >= 0);
    KCHECK_EQ(again, 0);
    KCHECK(gone_on);
    KCHECK(after >= 350 && after < 3000);
}

KTEST(no_program_starts_once_the_shutdown_save_has_begun)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *p = NULL;
    process_spawns_close(true);
    int closed = process_spawn("spin", argv, 2, NULL, &p);
    process_spawns_close(false);
    if (closed == 0 && p != NULL) {
        process_kill(p);
        process_wait(p, NULL, false, WAIT_FOREVER);
        process_release(p);
    }
    p = NULL;
    int open = process_spawn("spin", argv, 2, NULL, &p);
    if (open == 0) {
        process_kill(p);
        process_wait(p, NULL, false, WAIT_FOREVER);
        process_release(p);
    }
    KCHECK_EQ(closed, -EBUSY);
    KCHECK_EQ(open, 0);
    KCHECK(!process_spawns_closed());
}

KTEST(the_shutdown_stops_every_program_past_the_old_128)
{
    enum { COUNT = 140 };
    static struct process *spins[COUNT];
    const char *argv[] = { "spin", "sleep" };
    int started = 0;
    for (; started < COUNT; started++)
        if (process_spawn("spin", argv, 2, NULL, &spins[started]) != 0)
            break;
    int64_t first = started > 0 ? process_pid(spins[0]) : 0;
    size_t left = started == COUNT ? jobs_stop_programs(first, 1000) : 1;
    int gone = 0;
    for (int i = 0; i < started; i++) {
        if (process_wait(spins[i], NULL, false, timer_deadline_ms(left == 0 ? 2000 : 1)) == 0)
            gone++;
        else
            process_kill(spins[i]);
    }
    for (int i = 0; i < started; i++) {
        process_wait(spins[i], NULL, false, WAIT_FOREVER);
        process_release(spins[i]);
    }
    KCHECK_EQ(started, COUNT);
    KCHECK_EQ(left, 0);
    KCHECK_EQ(gone, COUNT);
}

/* ---- the switch-off watched (review r1) ------------------------------------------ */

static volatile bool block_off;             /* the replaced end hangs while true */
static uint32_t stops, stops_hung;
static uint64_t off_began_at, stopped_at;
static bool watchdog_armed_at_stop;

static void hanging_off(unsigned action, bool by_deadline)
{
    count_off(action, by_deadline);
    off_began_at = timer_uptime_ms();
    while (__atomic_load_n(&block_off, __ATOMIC_ACQUIRE))
        thread_sleep_ms(5);
}

static void count_stopped(unsigned action, bool hung)
{
    (void)action;
    struct hpet_nmi_status st;
    hpet_nmi_status(&st);
    watchdog_armed_at_stop = st.armed;
    stopped_at = timer_uptime_ms();
    __atomic_add_fetch(&stops, 1, __ATOMIC_ACQ_REL);
    if (hung)
        __atomic_add_fetch(&stops_hung, 1, __ATOMIC_ACQ_REL);
}

/* Whatever the test did: the switch-off let go, the watchdog armed again. */
static void unhang(void *unused)
{
    (void)unused;
    block_off = false;
    hpet_nmi_test_resume();
}

static bool wait_stops(uint32_t n, uint64_t ms)
{
    uint64_t until = timer_uptime_ms() + ms;
    while (__atomic_load_n(&stops, __ATOMIC_ACQUIRE) < n && timer_uptime_ms() < until)
        thread_sleep_ms(5);
    return __atomic_load_n(&stops, __ATOMIC_ACQUIRE) >= n;
}

KTEST(a_hung_switch_off_ends_safe_to_turn_off_once)
{
    KCHECK(ktest_at_end(unhang, NULL));
    struct hpet_nmi_status before;
    hpet_nmi_status(&before);
    struct power_test_hooks h = fake();
    h.off = hanging_off;
    h.stopped = count_stopped;
    h.off_limit_ms = 500;

    /* After a normal save: the firmware's switch-off never returns. */
    KCHECK(start(&h));
    stops = stops_hung = 0;
    watchdog_armed_at_stop = true;
    block_off = true;
    int asked = power_request(POWER_OFF);
    bool off_began = wait_offs(1, 5000);
    bool stopped = wait_stops(1, 5000);
    uint64_t waited = stopped_at - off_began_at;
    bool armed_then = watchdog_armed_at_stop;
    thread_sleep_ms(300);               /* a second stop would come now */
    uint32_t normal_stops = stops, normal_hung = stops_hung;
    block_off = false;                  /* it returns after all: nothing more */
    thread_sleep_ms(100);
    uint32_t normal_ends = offs;
    KCHECK(power_test_install(NULL));
    hpet_nmi_test_resume();

    /* After the deadline: the save hangs, then its switch-off too. */
    h.save_limit_ms = 600;
    KCHECK(start(&h));
    stops = stops_hung = 0;
    block_off = true;
    block_programs = true;
    int asked2 = power_request(POWER_RESTART);
    bool off_began2 = wait_offs(1, 5000);
    bool stopped2 = wait_stops(1, 5000);
    uint64_t waited2 = stopped_at - off_began_at;
    uint32_t by_deadline = offs_by_deadline;
    block_off = false;
    block_programs = false;
    thread_sleep_ms(300);
    uint32_t deadline_stops = stops, deadline_hung = stops_hung, deadline_ends = offs;
    KCHECK(power_test_install(NULL));
    hpet_nmi_test_resume();

    /* A switch-off that works ends the watch: no last resort. */
    h.save_limit_ms = 0;
    KCHECK(start(&h));
    stops = 0;
    int asked3 = power_request(POWER_OFF);
    bool off3 = wait_offs(1, 5000);
    thread_sleep_ms(800);               /* past the watch's 500 ms */
    uint32_t working_stops = stops;
    KCHECK(power_test_install(NULL));
    struct hpet_nmi_status after;
    hpet_nmi_status(&after);

    KCHECK_EQ(asked, 0);
    KCHECK(off_began);
    KCHECK(stopped);
    KCHECK(waited >= 450 && waited < 3000);
    KCHECK_EQ(normal_stops, 1);
    KCHECK_EQ(normal_hung, 1);
    KCHECK_EQ(normal_ends, 1);
    KCHECK(!armed_then);                /* the watchdog was off before the halt */
    KCHECK_EQ(asked2, 0);
    KCHECK(off_began2);
    KCHECK(stopped2);
    KCHECK(waited2 >= 450 && waited2 < 3000);
    KCHECK_EQ(by_deadline, 1);
    KCHECK_EQ(deadline_stops, 1);
    KCHECK_EQ(deadline_hung, 1);
    KCHECK_EQ(deadline_ends, 1);
    KCHECK_EQ(asked3, 0);
    KCHECK(off3);
    KCHECK_EQ(working_stops, 0);
    KCHECK_EQ(after.armed, before.armed);   /* and back on for the rest */
}

KTEST(an_urgent_switch_off_turns_a_restart_into_a_switch_off)
{
    /* initk takes the restart, stops its services (100 ms), and asks for
     * the restart; the battery empties meanwhile. */
    struct thread *initk = start_initk(0, true);
    KCHECK(initk != NULL);
    struct power_test_hooks h = fake();
    h.init = init_port;
    h.grace_ms = 60000;
    h.urgent_grace_ms = 5000;
    bool started = start(&h);
    int restart = power_request_clean(POWER_RESTART, NULL, false);
    uint64_t until = timer_uptime_ms() + 2000;
    while (__atomic_load_n(&init_asked, __ATOMIC_ACQUIRE) < 1 && timer_uptime_ms() < until)
        thread_sleep_ms(1);
    bool asked_restart = init_asked >= 1;
    int empty = power_request_clean(POWER_OFF, "Battery empty: shutting down...", true);
    bool ended = wait_offs(1, 5000);
    unsigned how = off_action;
    struct power_state st;
    power_state_get(&st);
    /* initk first: it was told again (urgent) and asks once more after
     * its 100 ms - while the hooks are still in place (-EBUSY). */
    stop_initk(initk);
    KCHECK(power_test_install(NULL));

    /* The restart's save already running when it empties. */
    KCHECK(start(&h));
    block_programs = true;
    int saving = power_request(POWER_RESTART);
    bool in_programs = wait_programs(1, 2000);
    int empty2 = power_request_clean(POWER_OFF, "Battery empty: shutting down...", true);
    struct power_state st2;
    power_state_get(&st2);
    block_programs = false;
    bool ended2 = wait_offs(1, 5000);
    unsigned how2 = off_action;
    KCHECK(power_test_install(NULL));

    /* A plain (not urgent) switch-off never turns a restart. */
    KCHECK(start(&h));
    block_programs = true;
    int saving3 = power_request(POWER_RESTART);
    bool in3 = wait_programs(1, 2000);
    int plain = power_request_clean(POWER_OFF, NULL, false);
    block_programs = false;
    bool ended3 = wait_offs(1, 5000);
    unsigned how3 = off_action;
    KCHECK(power_test_install(NULL));

    KCHECK(started);
    KCHECK_EQ(restart, 0);
    KCHECK(asked_restart);
    KCHECK_EQ(empty, -EBUSY);
    KCHECK(ended);
    KCHECK_EQ(how, POWER_OFF);
    KCHECK(st.urgent);
    KCHECK_EQ(saving, 0);
    KCHECK(in_programs);
    KCHECK_EQ(empty2, -EBUSY);
    KCHECK_EQ(st2.action, POWER_OFF);
    KCHECK(ended2);
    KCHECK_EQ(how2, POWER_OFF);
    KCHECK_EQ(saving3, 0);
    KCHECK(in3);
    KCHECK_EQ(plain, -EBUSY);
    KCHECK(ended3);
    KCHECK_EQ(how3, POWER_RESTART);
}
