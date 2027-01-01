/*
 * service_test.c - the kernel mechanisms of service management
 * (docs/SERVICES.md sections 2 and 3): process 1's rules, process
 * handles, groups, PROCESS_SPAWN, SYS_WAIT with pid -1, SYS_INIT.
 *
 * The test kernel never starts initk, so each test that needs a process 1
 * starts its own with SPAWN_INIT, with the test hook installed: its end
 * is reported to the test instead of stopping the kernel. The user-mode
 * half of the checks is user/programs/servicetest.c.
 */
#include "proc/process.h"
#include "proc/signal.h"
#include "proc/syscall_process.h"
#include "proc/port.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/leakcheck.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "abi/signal.h"
#include "test/ktest.h"
#include "proc/accounts.h"

/* Processes that stay for the whole test run: the account service
 * (kernel.c starts it for the tests). */
#define STAYING ((size_t)(accounts_service_attached() ? 1 : 0))

static volatile int init_exit_code;
static volatile bool init_ended;

static void init_hook(int exit_code)
{
    init_exit_code = exit_code;
    __atomic_store_n(&init_ended, true, __ATOMIC_RELEASE);
}

static void hook_on(void)
{
    init_ended = false;
    init_exit_code = 12345;
    process_init_test_hook(init_hook);
}

/* Wait for the hook (the test's process 1 ended): true within 20 s. */
static bool hook_heard(void)
{
    uint64_t end = timer_uptime_ms() + 20000;
    while (!__atomic_load_n(&init_ended, __ATOMIC_ACQUIRE) && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    return __atomic_load_n(&init_ended, __ATOMIC_ACQUIRE);
}

/* Start a program as root and collect its exit code. */
static int run_as(const struct cred *cred, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn_as(argv[0], argv, argc, NULL, "/", 0, cred, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

KTEST(process_one_cannot_be_ended_or_signalled)
{
    hook_on();
    const char *argv[] = { "spin", "sleep" };
    struct process *init;
    KCHECK_EQ(process_spawn_flags("spin", argv, 2, NULL, "/", SPAWN_INIT, &init), 0);
    KCHECK(process_is_init(init));
    struct process *found = process_init_get();
    KCHECK(found == init);
    if (found != NULL)
        process_put(found);

    /* One process 1 at a time. */
    struct process *second;
    KCHECK_EQ(process_spawn_flags("spin", argv, 2, NULL, "/", SPAWN_INIT, &second), -EBUSY);

    /* Every way to end it is refused, root and the kernel's helpers
     * included. */
    KCHECK_EQ(process_kill(init), -EPERM);
    KCHECK_EQ(process_end(NULL, process_pid(init)), -EPERM);
    KCHECK_EQ(signal_send_kernel(init, SIGTERM, 0), -EPERM);
    KCHECK_EQ(signal_send_kernel(init, SIGKILL, 0), -EPERM);
    KCHECK_EQ(signal_send_kernel(init, SIGINT, 0), -EPERM);
    KCHECK_EQ(signal_polite_stop(init, 0), -EPERM);
    KCHECK(!signal_stop_pending(init));
    KCHECK(process_unstoppable(init));
    /* Signals that do nothing by default reach it. */
    KCHECK_EQ(signal_send_kernel(init, SIGCHLD, 0), 0);
    KCHECK_EQ(signal_send_kernel(init, 0, 0), 0);
    /* A group signal skips it. */
    KCHECK_EQ(process_group_signal(process_group(init), SIGKILL, 0), 0);
    KCHECK_EQ(process_group_count(process_group(init)), 1);
    thread_sleep_ms(50);
    KCHECK(!process_has_ended(init));

    /* Forgotten, it is an ordinary process again. */
    process_init_test_forget();
    KCHECK(!process_is_init(init));
    KCHECK_EQ(process_kill(init), 0);
    int code;
    process_wait(init, &code, false, WAIT_FOREVER);
    KCHECK_EQ(code, EXIT_KILLED);
    process_release(init);
    KCHECK(!init_ended);                /* forgotten: not process 1's end */
    process_init_test_hook(NULL);
}

KTEST(the_end_of_process_one_is_reported_with_its_exit_code)
{
    /* An exit... */
    hook_on();
    const char *argv[] = { "servicetest", "exit-later", "3" };
    struct process *init;
    KCHECK_EQ(process_spawn_flags("servicetest", argv, 3, NULL, "/", SPAWN_INIT, &init), 0);
    KCHECK(hook_heard());
    KCHECK_EQ(init_exit_code, 3);
    KCHECK(!process_is_init(init));     /* the hook forgot it */
    int code;
    process_wait(init, &code, false, WAIT_FOREVER);
    process_release(init);

    /* ...and a crash: the hook hears the crash code (without the hook,
     * the kernel would panic with the crash report). */
    hook_on();
    const char *crash[] = { "crashme", "null" };
    KCHECK_EQ(process_spawn_flags("crashme", crash, 2, NULL, "/", SPAWN_INIT, &init), 0);
    KCHECK(hook_heard());
    KCHECK(EXIT_IS_CRASH(init_exit_code));
    process_wait(init, &code, false, WAIT_FOREVER);
    process_release(init);
    process_init_test_hook(NULL);
}

KTEST(process_handles_groups_and_wait_any_from_user_mode)
{
    uint64_t handles_before = process_objects_live();
    const char *argv[] = { "servicetest", "user" };
    struct cred root = CRED_ROOT, user = CRED_USER;
    KCHECK_EQ(run_as(&root, argv, 2), 0);
    KCHECK_EQ(run_as(&user, argv, 2), 0);
    KCHECK_EQ(process_objects_live(), handles_before);  /* every handle freed */
    struct process_info info[4];
    KCHECK_EQ(process_snapshot(info, 4), STAYING);            /* nothing left behind */
}

KTEST(process_one_adopts_orphans_and_uses_its_calls)
{
    uint64_t handles_before = process_objects_live();
    hook_on();
    const char *argv[] = { "servicetest", "init" };
    struct process *init;
    KCHECK_EQ(process_spawn_flags("servicetest", argv, 2, NULL, "/", SPAWN_INIT, &init), 0);
    KCHECK(hook_heard());
    KCHECK_EQ(init_exit_code, 0);
    int code;
    process_wait(init, &code, false, WAIT_FOREVER);
    process_release(init);
    process_init_test_hook(NULL);
    KCHECK_EQ(process_objects_live(), handles_before);
    /* Its port name is free again (the port died with it). */
    struct port *port = port_lookup(PORT_NAME_INIT);
    KCHECK(port == NULL);
    if (port != NULL)
        kobject_put(&port->object);
    uint64_t end = timer_uptime_ms() + 5000;
    struct process_info info[4];
    while (process_snapshot(info, 4) != STAYING && timer_uptime_ms() < end)
        thread_sleep_ms(10);
    KCHECK_EQ(process_snapshot(info, 4), STAYING);
}

KTEST(orphans_without_process_one_are_released_as_before)
{
    /* No process 1: the orphans' descriptors go when they end. */
    struct process *found = process_init_get();
    KCHECK(found == NULL);
    if (found != NULL)
        process_put(found);
    const char *argv[] = { "servicetest", "orphans", "2" };
    struct cred root = CRED_ROOT;
    KCHECK_EQ(run_as(&root, argv, 3), 0);
    uint64_t end = timer_uptime_ms() + 5000;
    struct process_info info[4];
    while (process_snapshot(info, 4) != STAYING && timer_uptime_ms() < end)
        thread_sleep_ms(10);
    KCHECK_EQ(process_snapshot(info, 4), STAYING);
}

/* K1560: the orphans' hand-off, seen from inside the ending parent. */
static int64_t orphan_parent_pid;               /* the maker: the first to end */
static volatile int orphans_still_ours = -1;    /* children naming it, after step 3 */
static struct process_info orphan_snapshot[16];

static void orphans_hook(struct process *p)
{
    /* The first servicetest to end is the maker (its children sleep
     * first, and the hook is gone by the time they end). */
    int64_t none = -1;
    if (strcmp(p->name, "servicetest") != 0 ||
        !__atomic_compare_exchange_n(&orphan_parent_pid, &none, process_pid(p), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    size_t n = process_snapshot(orphan_snapshot, 16);
    int ours = 0;
    for (size_t i = 0; i < n; i++)
        ours += orphan_snapshot[i].parent_pid == orphan_parent_pid;
    orphans_still_ours = ours;
}

/*
 * K1560: an ending parent without a process 1 lets its children go at the
 * moment it hands them on, under the process lock - it used to keep them
 * on a list of its own and release them one by one after the lock, while
 * a terminal's shell among them could release itself meanwhile (freed
 * twice: found by the fuzzer; a_program_ending_with_terminals_open...
 * in terminal_test.c runs that case). Right after the hand-off no live
 * process still names the parent, and they all go when they end.
 */
KTEST(an_ending_parent_lets_its_orphans_go_at_once)
{
    struct process *found = process_init_get();
    KCHECK(found == NULL);
    if (found != NULL)
        process_put(found);
    const char *argv[] = { "servicetest", "orphans", "2" };
    struct cred root = CRED_ROOT;
    struct process *maker = NULL;
    orphans_still_ours = -1;
    orphan_parent_pid = -1;
    process_orphans_test_hook(orphans_hook);
    /* Its children sleep 300 ms first: they still live at its end. */
    KCHECK_EQ(process_spawn_as("servicetest", argv, 3, NULL, "/", 0, &root, &maker), 0);
    if (maker == NULL) {
        process_orphans_test_hook(NULL);
        return;
    }
    int64_t maker_pid = process_pid(maker);
    int code = -1;
    process_wait(maker, &code, false, WAIT_FOREVER);
    process_orphans_test_hook(NULL);
    process_release(maker);
    KCHECK_EQ(code, 0);
    KCHECK_EQ(orphan_parent_pid, maker_pid);
    KCHECK_EQ(orphans_still_ours, 0);   /* -1: the hook never ran */
    uint64_t end = timer_uptime_ms() + 5000;
    struct process_info info[4];
    while (process_snapshot(info, 4) != STAYING && timer_uptime_ms() < end)
        thread_sleep_ms(10);
    KCHECK_EQ(process_snapshot(info, 4), STAYING);
}

KTEST(kernel_spawned_processes_have_their_own_group)
{
    const char *argv[] = { "spin", "sleep" };
    struct process *a, *b;
    KCHECK_EQ(process_spawn_flags("spin", argv, 2, NULL, "/", 0, &a), 0);
    KCHECK_EQ(process_spawn_flags("spin", argv, 2, NULL, "/", SPAWN_HOLD, &b), 0);
    KCHECK_EQ(process_group(a), process_pid(a));
    KCHECK_EQ(process_group(b), process_pid(b));
    KCHECK_EQ(process_group_count(process_group(a)), 1);
    KCHECK_EQ(process_group_signal(process_group(a), SIGTERM, 0), 1);
    int code;
    process_wait(a, &code, false, WAIT_FOREVER);
    KCHECK_EQ(code, EXIT_KILLED);               /* SIGTERM's default (abi/signal.h) */
    KCHECK_EQ(process_ended_by(a), -1);         /* the kernel asked */
    KCHECK_EQ(process_group_count(process_group(a)), 0);
    KCHECK(!process_has_ended(b));
    process_release(a);
    /* SPAWN_HOLD: the extra reference outlives the collection. */
    KCHECK_EQ(process_kill(b), 0);
    process_wait(b, &code, false, WAIT_FOREVER);
    process_release(b);
    struct process_status st;
    process_status_get(b, &st);
    KCHECK_EQ(st.state, PROCESS_STATUS_ENDED);
    KCHECK_EQ(st.exit_code, EXIT_KILLED);
    process_put(b);
}
