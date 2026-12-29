/*
 * taskman_test.c - tests for what a task manager needs from the kernel:
 *
 *   SYS_PROCESS_LIST   process_list()       every program, with its numbers
 *   SYS_CPU_STATS      sched_cpu_snapshot() per-processor tick counters
 *   SYS_PROCESS_END    process_end()        "End task" for any program
 *
 * The kernel functions are tested directly (with real spawned programs
 * standing in for a task manager and its victims), and the system calls
 * from user mode: `syscalltest taskman` feeds them every bad pointer and
 * size, and `syscalltest end PID` ends a program that is NOT its child -
 * once from the foreground (allowed) and once from the background (not).
 * SYS_STATS (abi/stats.h, proc/syscall_stats.c) is checked the same two
 * ways: the memory breakdown and a program's details from the kernel
 * side, bad arguments from user mode.
 * Finally the task manager program checks its own arithmetic
 * (`taskmgr --selftest`: counter deltas, ring buffers, sorting, filter,
 * rates and units, the memory composition, columns and menus) and its
 * reference pictures.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/syscall_stats.h"
#include "mm/pmm.h"
#include "sched/thread.h"
#include "session/session.h"
#include "drivers/timer.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "mm/memory.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "test/ktest.h"

/* ------------------------------------------------------------- helpers -- */

/* Start a program from the kernel and wait for its exit code (or return
 * the spawn error). `flags`: SPAWN_FOREGROUND or 0. */
static int run_flags(const char *const *argv, size_t argc, unsigned flags)
{
    struct process *p;
    int err = process_spawn_flags(argv[0], argv, argc, NULL, "/", flags, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    if (flags & SPAWN_FOREGROUND)
        process_set_foreground(0);      /* the test owns the console again */
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run_flags(run_argv_, sizeof run_argv_ / sizeof run_argv_[0], 0);         \
})

/* Start `spin <mode>` from the kernel (no parent). NULL if it failed. */
static struct process *spawn_spin(const char *mode)
{
    const char *argv[] = { "spin", mode };
    struct process *p;
    return process_spawn("spin", argv, 2, NULL, &p) == 0 ? p : NULL;
}

/* End `p` (if still running), wait, collect: no test leaves a program
 * behind, even when a check failed half-way. */
static void finish(struct process *p)
{
    if (p == NULL)
        return;
    process_kill(p);
    process_wait(p, NULL, false, WAIT_FOREVER);
    process_release(p);
}

/* The whole list, fetched in pieces exactly as SYS_PROCESS_LIST does. */
static struct process_entry listing[PROCESS_LIST_MAX];

static size_t list_all(void)
{
    size_t count = 0;
    int64_t after = 0;
    while (count < PROCESS_LIST_MAX) {
        size_t got = process_list(listing + count, 3, after);   /* odd piece size on purpose */
        if (got == 0)
            break;
        count += got;
        after = listing[count - 1].pid;
    }
    return count;
}

/* The entry for `pid` in a fresh listing, or NULL. */
static const struct process_entry *find_entry(int64_t pid)
{
    size_t count = list_all();
    for (size_t i = 0; i < count; i++)
        if (listing[i].pid == pid)
            return &listing[i];
    return NULL;
}

/* ------------------------------------------------------- process list -- */

KTEST(process_list_shows_a_spawned_program_with_sane_numbers)
{
    uint64_t before = timer_uptime_ms();
    struct process *p = spawn_spin("sleep");
    KCHECK(p != NULL);
    int64_t pid = process_pid(p);
    thread_sleep_ms(30);                            /* let it reach user mode */

    const struct process_entry *e = find_entry(pid);
    bool ok = e != NULL && strcmp(e->name, "spin") == 0 && e->parent_pid == 0 &&
              e->state == PROCESS_ENTRY_RUNNING && e->exit_code == 0 &&
              e->threads == 1 && e->memory_bytes >= PAGE_SIZE &&
              e->memory_bytes % PAGE_SIZE == 0 && e->start_ms >= before &&
              e->start_ms <= timer_uptime_ms() && (e->flags & PROCESS_ENTRY_SYSTEM) &&
              !(e->flags & PROCESS_ENTRY_FOREGROUND) && e->uid == UID_ROOT;
    finish(ok ? NULL : p);
    KCHECK(ok);

    /* The list is in pid order without repeats, whatever the piece size. */
    size_t count = list_all();
    for (size_t i = 1; i < count; i++)
        KCHECK(listing[i].pid > listing[i - 1].pid);
    /* after_pid picks up exactly where asked. */
    struct process_entry one;
    KCHECK_EQ(process_list(&one, 1, pid - 1), 1);
    KCHECK_EQ(one.pid, pid);
    KCHECK_EQ(process_list(&one, 0, 0), 0);

    /* Finished but not yet collected: listed as FINISHED, killed, no
     * threads. Collected: gone from the list. */
    KCHECK_EQ(process_kill(p), 0);
    int code;
    KCHECK_EQ(process_wait(p, &code, false, timer_deadline_ms(2000)), 0);
    e = find_entry(pid);
    ok = e != NULL && e->state == PROCESS_ENTRY_FINISHED && e->exit_code == EXIT_KILLED &&
         e->threads == 0;
    process_release(p);
    KCHECK(ok);
    KCHECK(find_entry(pid) == NULL);
}

KTEST(process_list_counts_cpu_time_even_after_the_end)
{
    struct process *p = spawn_spin("busy");         /* burns CPU forever */
    KCHECK(p != NULL);
    thread_sleep_ms(300);
    const struct process_entry *e = find_entry(process_pid(p));
    uint64_t used = e != NULL ? e->cpu_time_ms : 0;
    process_kill(p);
    process_wait(p, NULL, false, WAIT_FOREVER);
    e = find_entry(process_pid(p));
    uint64_t after_end = e != NULL ? e->cpu_time_ms : 0;
    process_release(p);
    /* 300 ms with nothing else to do (the test sleeps): even on one slow
     * emulated CPU it gets far more than 30 ms. */
    KCHECK(used >= 30);
    KCHECK(used <= 300 + 50);
    KCHECK(after_end >= used);                     /* kept by the zombie */
}

/* ----------------------------------------------------------- cpu stats -- */

KTEST(cpu_stats_cover_every_online_cpu_and_advance)
{
    static struct cpu_sched_info first[MAX_CPUS], second[MAX_CPUS];
    struct sched_stats stats;
    sched_get_stats(&stats);
    size_t count = sched_cpu_snapshot(first, MAX_CPUS);
    KCHECK_EQ(count, stats.cpus);
    /* Count the online mask's bits by hand (no libgcc in the kernel). */
    size_t online = 0;
    for (uint64_t mask = smp_online_cpus(); mask != 0; mask &= mask - 1)
        online++;
    KCHECK_EQ(count, online);
    KCHECK(count >= 1);
    KCHECK_EQ(first[0].index, 0);

    thread_sleep_ms(100);
    KCHECK_EQ(sched_cpu_snapshot(second, MAX_CPUS), count);
    for (size_t i = 0; i < count; i++) {
        KCHECK_EQ(second[i].index, first[i].index);
        KCHECK(first[i].idle_ticks <= first[i].total_ticks);
        KCHECK(second[i].idle_ticks <= second[i].total_ticks);
        /* Counters only grow - and a CPU's timer keeps ticking, busy or
         * not: 100 ms is ~100 ticks; allow for a sluggish emulator. */
        KCHECK(second[i].total_ticks >= first[i].total_ticks + 10);
        KCHECK(second[i].idle_ticks >= first[i].idle_ticks);
        KCHECK(second[i].online_ms <= timer_uptime_ms());
    }
    /* A smaller buffer gets exactly that many. */
    KCHECK_EQ(sched_cpu_snapshot(first, 1), 1);
}

/* ------------------------------------------------------------ SYS_STATS -- */

KTEST(memory_stats_parts_fit_inside_the_ram_in_use)
{
    struct process *p = spawn_spin("sleep");        /* a program for sure */
    KCHECK(p != NULL);
    thread_sleep_ms(20);
    const struct process_entry *e = find_entry(process_pid(p));
    uint64_t spin_memory = e != NULL ? e->memory_bytes : 0;
    struct memory_stats m;
    stats_memory(&m);
    finish(p);

    KCHECK(m.managed > 0);
    KCHECK(m.available <= m.managed);
    KCHECK(m.reported >= m.managed);
    KCHECK_EQ(m.not_managed, m.reported - m.managed);
    KCHECK(m.peak_used >= m.managed - m.available - (4u << 20));
    /* The biggest free piece is free, and with any free RAM there is one. */
    KCHECK(m.largest_free <= m.available);
    KCHECK(m.available == 0 || m.largest_free >= PAGE_SIZE);
    KCHECK(m.largest_free % PAGE_SIZE == 0);
    /* The parts are separate pages: together no more than what is in
     * use (a few MiB of slack: the numbers are read one after another
     * while the machine runs). */
    uint64_t parts = m.programs + m.shared + m.file_cache + m.page_cache + m.kernel_heap +
                     m.page_tables;
    KCHECK(parts <= m.managed - m.available + (4u << 20));
    KCHECK(spin_memory >= PAGE_SIZE);
    KCHECK(m.programs >= spin_memory);
    /* A running program has at least four levels of page table. */
    KCHECK(m.page_tables >= 4 * PAGE_SIZE);
    KCHECK(m.kernel_heap > 0);
    KCHECK(m.kernel_heap_used <= m.kernel_heap);
    KCHECK(m.file_cache_dirty <= m.file_cache);
    /* K94: promised memory has no RAM behind it (it is not "in use"), and
     * both new numbers count whole pages. */
    KCHECK(m.promised % PAGE_SIZE == 0);
    KCHECK(m.page_cache % PAGE_SIZE == 0);
    /* K834: the background reclaim's marks, above the reserve, in order;
     * what was given back, in whole pages. */
    KCHECK(m.reclaim_low > (uint64_t)USER_MEMORY_RESERVE_PAGES * PAGE_SIZE);
    KCHECK(m.reclaim_high > m.reclaim_low);
    KCHECK(m.reclaimed_background % PAGE_SIZE == 0);
    KCHECK(m.reclaimed_direct % PAGE_SIZE == 0);
}

KTEST(largest_free_run_is_a_real_contiguous_block)
{
    struct pmm_stats before;
    pmm_get_stats(&before);
    uint64_t largest = pmm_largest_free_run();
    KCHECK(largest >= 1);
    KCHECK(largest <= before.free_pages);
    /* A block of up to 8 pages that fits must really be there. */
    size_t want = largest < 8 ? (size_t)largest : 8;
    phys_addr_t block = pmm_alloc_pages(want);
    KCHECK(block != PHYS_NULL);
    if (block != PHYS_NULL)
        pmm_free_pages(block, want);
}

/* K14: a program's file traffic is counted - filetest writes and reads
 * back a megabyte in /tmp - and only its own account (or root) is told. */
KTEST(process_details_count_file_traffic_for_its_own_account)
{
    const char *argv[] = { "filetest" };
    struct cred user = CRED_USER, root = CRED_ROOT, other = { UID_USER + 1, GID_USERS, 0 };
    struct process *p;
    KCHECK_EQ(process_spawn_as("filetest", argv, 1, NULL, "/", 0, &user, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    int64_t pid = process_pid(p);
    struct process_details *d = kmalloc(sizeof *d);
    KCHECK(d != NULL);
    if (d == NULL) {
        process_release(p);
        return;
    }
    KCHECK_EQ(process_get_details(pid, &user, d), 0);
    uint64_t read = d->file_read_bytes, written = d->file_written_bytes;
    uint32_t mine = d->flags;
    KCHECK_EQ(process_get_details(pid, &root, d), 0);
    uint64_t root_read = d->file_read_bytes;
    KCHECK_EQ(process_get_details(pid, &other, d), 0);
    struct process_details hidden = *d;
    kfree(d);
    process_release(p);

    KCHECK_EQ(code, 0);
    KCHECK(written >= (1u << 20));
    KCHECK(read >= (1u << 20));
    KCHECK_EQ(root_read, read);
    KCHECK(!(mine & PROCESS_DETAIL_IO_HIDDEN));
    KCHECK(hidden.flags & PROCESS_DETAIL_IO_HIDDEN);
    KCHECK_EQ(hidden.file_read_bytes, 0);
    KCHECK_EQ(hidden.file_written_bytes, 0);
}

KTEST(process_details_tell_path_command_line_and_cwd)
{
    /* A program that ends at once: its details are kept while it is a
     * zombie (not yet collected), then it is gone. */
    const char *argv[] = { "args", "two words", "", "plain" };
    struct process *p;
    KCHECK_EQ(process_spawn_in("args", argv, 4, NULL, "/tmp", &p), 0);
    process_wait(p, NULL, false, WAIT_FOREVER);
    int64_t pid = process_pid(p);
    struct process_details d;
    struct cred root = CRED_ROOT, user = CRED_USER;
    int as_root = process_get_details(pid, &root, &d);
    struct process_details seen = d;
    int as_user = process_get_details(pid, &user, &d);
    struct process_details hidden = d;
    process_release(p);
    int after = process_get_details(pid, &root, &d);

    KCHECK_EQ(as_root, 0);
    KCHECK_EQ(seen.pid, pid);
    KCHECK_EQ(seen.parent_pid, 0);
    KCHECK(strcmp(seen.path, "/bin/args") == 0);
    KCHECK(strcmp(seen.command_line, "args \"two words\" \"\" plain") == 0);
    KCHECK(strcmp(seen.cwd, "/tmp") == 0);
    KCHECK(seen.flags & PROCESS_DETAIL_FINISHED);
    KCHECK(seen.flags & PROCESS_DETAIL_SYSTEM);
    KCHECK(!(seen.flags & (PROCESS_DETAIL_CWD_HIDDEN | PROCESS_DETAIL_CUT)));
    KCHECK_EQ(seen.uid, UID_ROOT);
    KCHECK_EQ(seen.private_bytes, 0);               /* a zombie owns no memory */
    KCHECK(!(seen.flags & PROCESS_DETAIL_COMMAND_HIDDEN));
    /* Another account's program: not its path, command line or working
     * directory (audit 7, K965: the arguments can name a person's files
     * or carry a token); its name, account and numbers, yes. */
    KCHECK_EQ(as_user, 0);
    KCHECK(hidden.flags & PROCESS_DETAIL_CWD_HIDDEN);
    KCHECK(hidden.flags & PROCESS_DETAIL_COMMAND_HIDDEN);
    KCHECK_EQ(hidden.cwd[0], '\0');
    KCHECK_EQ(hidden.path[0], '\0');
    KCHECK_EQ(hidden.command_line[0], '\0');
    KCHECK_EQ(hidden.pid, pid);
    KCHECK_EQ(hidden.uid, UID_ROOT);
    KCHECK_EQ(after, -ESRCH);
    KCHECK_EQ(process_get_details(999999, &root, &d), -ESRCH);
    KCHECK_EQ(process_get_details(0, &root, &d), -ESRCH);

    /* A running program: its memory, and a command line too long to keep
     * whole is cut after the last argument that fits. */
    static const char long_arg[] = "0123456789012345678901234567890123456789";
    const char *many[12] = { "spin", "sleep" };
    for (int i = 2; i < 12; i++)
        many[i] = long_arg;
    KCHECK_EQ(process_spawn("spin", many, 12, NULL, &p), 0);
    thread_sleep_ms(20);
    int running = process_get_details(process_pid(p), &root, &d);
    finish(p);
    KCHECK_EQ(running, 0);
    KCHECK(d.private_bytes >= PAGE_SIZE);
    KCHECK(!(d.flags & PROCESS_DETAIL_FINISHED));
    KCHECK(d.flags & PROCESS_DETAIL_CUT);
    size_t length = strlen(d.command_line);
    KCHECK(length < sizeof d.command_line);
    KCHECK(length > 200);
    KCHECK(strncmp(d.command_line, "spin sleep 0123", 15) == 0);
    KCHECK(d.command_line[length - 1] == '9');      /* ends on a whole argument */
}

/* -------------------------------------------------------- ending tasks -- */

KTEST(process_end_follows_its_rules)
{
    /* Two programs started by the kernel: neither is the other's child. */
    struct process *manager = spawn_spin("sleep");
    struct process *victim = spawn_spin("sleep");
    bool spawned = manager != NULL && victim != NULL;
    if (!spawned) {
        finish(manager);
        finish(victim);
    }
    KCHECK(spawned);
    int64_t victim_pid = process_pid(victim);
    int64_t manager_pid = process_pid(manager);     /* manager is freed before the checks */
    thread_sleep_ms(20);

    int self = process_end(manager, manager_pid);
    int missing = process_end(manager, 999999);
    int zero = process_end(manager, 0);
    int negative = process_end(manager, -3);
    /* Not in the foreground: may not end someone else's program. */
    process_set_foreground(0);
    int background = process_end(manager, victim_pid);
    int code_before = 12345;
    int still_running = process_wait(victim, &code_before, false, timer_ticks());
    /* In the foreground: may. */
    process_set_foreground(manager_pid);
    int foreground = process_end(manager, victim_pid);
    process_set_foreground(0);
    int code = 0;
    int waited = process_wait(victim, &code, false, timer_deadline_ms(2000));
    int again = process_end(manager, victim_pid);  /* finished, not yet collected */
    int64_t ended_by = process_ended_by(victim);
    process_release(victim);
    int collected = process_end(manager, victim_pid);
    int64_t manager_ended_by = process_ended_by(manager);
    finish(manager);

    KCHECK_EQ(self, -EINVAL);
    KCHECK_EQ(missing, -ESRCH);
    KCHECK_EQ(zero, -ESRCH);
    KCHECK_EQ(negative, -ESRCH);
    KCHECK_EQ(background, -EPERM);
    KCHECK_EQ(still_running, -ETIMEDOUT);
    KCHECK_EQ(foreground, 0);
    KCHECK_EQ(waited, 0);
    KCHECK_EQ(code, EXIT_KILLED);
    KCHECK_EQ(again, -ESRCH);
    KCHECK_EQ(ended_by, manager_pid);
    KCHECK_EQ(collected, -ESRCH);
    KCHECK_EQ(manager_ended_by, 0);                 /* process_kill: not "ended" */
}

KTEST(process_end_from_a_program_ends_a_non_child)
{
    struct process *victim = spawn_spin("sleep");
    KCHECK(victim != NULL);
    char pid_text[24];
    ksnprintf(pid_text, sizeof pid_text, "%ld", process_pid(victim));
    const char *argv[] = { "syscalltest", "end", pid_text };

    /* From the background: refused, the victim keeps running. */
    int background = run_flags(argv, 3, 0);
    int code = 12345;
    int still_running = process_wait(victim, &code, false, timer_ticks());
    /* From the foreground: ended, as "killed". */
    int foreground = run_flags(argv, 3, SPAWN_FOREGROUND);
    int waited = process_wait(victim, &code, false, timer_deadline_ms(2000));
    finish(victim);

    KCHECK_EQ(background, EPERM);
    KCHECK_EQ(still_running, -ETIMEDOUT);
    KCHECK_EQ(foreground, 0);
    KCHECK_EQ(waited, 0);
    KCHECK_EQ(code, EXIT_KILLED);

    /* Ending something that already ended: "no such process". */
    KCHECK_EQ(run_flags(argv, 3, SPAWN_FOREGROUND), ESRCH);
}

KTEST(task_manager_system_calls_reject_bad_arguments)
{
    /* Bad pointers, zero and huge sizes, impossible pids, own children,
     * finished programs - from user mode (user/programs/syscalltest.c). */
    KCHECK_EQ(RUN("syscalltest", "taskman"), 0);
}

/* ------------------------------------------------ the kernel's threads -- */

static volatile bool row_thread_stop;

/* Busy for a while (so it has CPU time to show), then waits to be told. */
static int row_thread(void *unused)
{
    (void)unused;
    uint64_t end = timer_uptime_ms() + 250;
    while (timer_uptime_ms() < end)
        cpu_relax();
    while (!__atomic_load_n(&row_thread_stop, __ATOMIC_ACQUIRE))
        thread_sleep_ms(200);
    return 0;
}

static struct kernel_thread_entry kthreads[KERNEL_THREADS_MAX];

static const struct kernel_thread_entry *kthread_named(size_t n, const char *name)
{
    for (size_t i = 0; i < n && i < KERNEL_THREADS_MAX; i++)
        if (strcmp(kthreads[i].name, name) == 0)
            return &kthreads[i];
    return NULL;
}

/*
 * K145: the Task Manager shows each kernel thread as a row of its own
 * under Kovalen's group - from STATS_THREADS: every kernel thread with
 * its name, state and CPU time; never a program's thread, never the
 * processors' idle threads; exact CPU time for root, 100 ms steps for
 * anyone else.
 */
KTEST(kernel_threads_are_listed_one_row_each_with_names)
{
    row_thread_stop = false;
    struct thread *t = thread_create("kt-taskrow", row_thread, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        return;
    struct process *spin = spawn_spin("sleep");
    thread_sleep_ms(400);               /* its busy part is over */

    size_t total = stats_kernel_threads(kthreads, KERNEL_THREADS_MAX, true);
    const struct kernel_thread_entry *e = kthread_named(total, "kt-taskrow");
    bool found = e != NULL;
    uint64_t root_ns = found ? e->cpu_ns : 0;
    bool root_exact = found && !(e->flags & KERNEL_THREAD_COARSE);
    bool waiting = found && e->state == KERNEL_THREAD_WAITING && e->cpu == -1;
    bool idle_listed = false, spin_listed = kthread_named(total, "spin") != NULL;
    for (size_t i = 0; i < total && i < KERNEL_THREADS_MAX; i++)
        if (kthreads[i].id == 0 || strcmp(kthreads[i].name, "idle") == 0)
            idle_listed = true;
    size_t counted = stats_kernel_threads(NULL, 0, true);

    size_t user_total = stats_kernel_threads(kthreads, KERNEL_THREADS_MAX, false);
    e = kthread_named(user_total, "kt-taskrow");
    bool user_found = e != NULL;
    bool coarse = user_found && (e->flags & KERNEL_THREAD_COARSE) &&
                  e->cpu_ns % (100ull * 1000 * 1000) == 0 && e->cpu_ns <= root_ns;

    /* The Task Manager's own rows, from user mode, as root and as a person. */
    const char *argv[] = { "taskmgr", "--kernel-threads" };
    int root_code = run_flags(argv, 2, 0);
    const struct cred user = CRED_USER;
    struct process *p;
    int user_code = -1;
    if (process_spawn_as("taskmgr", argv, 2, NULL, "/", 0, &user, &p) == 0) {
        process_wait(p, &user_code, false, WAIT_FOREVER);
        process_release(p);
    }

    __atomic_store_n(&row_thread_stop, true, __ATOMIC_RELEASE);
    thread_join(t);
    finish(spin);
    size_t after = stats_kernel_threads(kthreads, KERNEL_THREADS_MAX, true);
    bool gone = kthread_named(after, "kt-taskrow") == NULL;

    KCHECK(found);
    KCHECK(root_exact);
    KCHECK(root_ns >= 100ull * 1000 * 1000);    /* its busy quarter second */
    KCHECK(waiting);
    KCHECK(!idle_listed);
    KCHECK(!spin_listed);
    KCHECK(counted >= total - 1 && counted <= total + 1);   /* max 0: the count */
    KCHECK(user_found);
    KCHECK(coarse);
    KCHECK_EQ(root_code, 0);
    KCHECK_EQ(user_code, 0);
    KCHECK(gone);
}

/* --------------------------------------------- the program's own maths -- */

KTEST(task_manager_program_passes_its_selftest)
{
    /* Counter deltas with wrap-around and stalls, ring buffers, sorting
     * stability, the filter (user/programs/taskmgr/model.c). */
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("taskmgr", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("taskmgr", "--selftest"), 0);
}
