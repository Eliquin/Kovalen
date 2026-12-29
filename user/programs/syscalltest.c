/*
 * syscalltest - attacks the system call interface with bad arguments.
 *
 * Every call here is WRONG on purpose: bad pointers, pointers into the
 * kernel, impossible sizes, handles that don't exist. The kernel must
 * answer each with the right error code - and must not crash, hang, or
 * leak memory. Exit code = number of failures (0 = all passed).
 */
#include "kovalen.h"
#include "security.h"

static int failures;

#define EXPECT(call, expected)                                                 \
    do {                                                                       \
        int64_t got_ = (int64_t)(call);                                        \
        if (got_ != (int64_t)(expected)) {                                     \
            printf("syscalltest: FAILED line %d: %s = %ld, expected %ld\n",    \
                   __LINE__, #call, (long)got_, (long)(expected));             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

#define CHECK(condition) EXPECT(!!(condition), 1)

#define KERNEL_ADDRESS  0xffffffff80000000ull
#define UNMAPPED        0x0000000000001000ull
#define NONCANONICAL    0x0000900000000000ull

static void test_basic(void)
{
    EXPECT(syscall0(9999), -ENOSYS);
    EXPECT(syscall0(SYS_COUNT), -ENOSYS);
    EXPECT(syscall0((uint64_t)-1), -ENOSYS);
    EXPECT(getpid() > 0, 1);
    EXPECT(syscall0(SYS_YIELD), 0);

    uint64_t before = uptime_ms();
    EXPECT(sleep_ms(20), 0);
    EXPECT(uptime_ms() - before >= 20, 1);
    EXPECT(sleep_ms(0), 0);

    int64_t now = 0;
    EXPECT(unix_time(&now), 0);
    EXPECT(now > 1600000000, 1);            /* after September 2020 */
    EXPECT(unix_time((int64_t *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(unix_time((int64_t *)UNMAPPED), -EFAULT);
    EXPECT(unix_time((int64_t *)0x400000), -EFAULT);   /* our code: read-only */
}

static void test_console(void)
{
    EXPECT(console_write("", 0), 0);
    EXPECT(console_write((const char *)KERNEL_ADDRESS, 16), -EFAULT);
    EXPECT(console_write((const char *)UNMAPPED, 16), -EFAULT);
    EXPECT(console_write((const char *)NONCANONICAL, 16), -EFAULT);
    EXPECT(console_write("x", (size_t)-1), -EFAULT);    /* wraps around */
    EXPECT(console_read(NULL, 0), 0);
    EXPECT(console_read((char *)KERNEL_ADDRESS, 16), -EFAULT);
}

static void test_processes(void)
{
    const char *argv[] = { "args" };
    EXPECT(spawn("no-such-program", argv, 1), -ENOENT);
    EXPECT(spawn((const char *)KERNEL_ADDRESS, argv, 1), -EFAULT);
    EXPECT(spawn("args", (const char *const *)KERNEL_ADDRESS, 1), -EFAULT);
    EXPECT(spawn("args", argv, SPAWN_MAX_ARGS + 1), -E2BIG);
    const char *bad_argv[] = { "args", (const char *)UNMAPPED };
    EXPECT(spawn("args", bad_argv, 2), -EFAULT);

    /* A name longer than any program can't exist. */
    char long_name[200];
    memset(long_name, 'a', sizeof long_name - 1);
    long_name[sizeof long_name - 1] = '\0';
    EXPECT(spawn(long_name, argv, 1), -ENOENT);

    /* Arguments that together are too big. */
    static char huge[SPAWN_MAX_ARG_BYTES + 10];
    memset(huge, 'h', sizeof huge - 1);
    const char *huge_argv[] = { "args", huge };
    EXPECT(spawn("args", huge_argv, 2), -E2BIG);

    /* Only our own children can be waited for or killed. */
    EXPECT(wait_child(1, NULL), -ECHILD);         /* pid 1: not our child */
    EXPECT(wait_child(getpid(), NULL), -ECHILD);  /* ourselves */
    EXPECT(wait_child(-5, NULL), -ECHILD);
    EXPECT(kill(getpid()), -ESRCH);
    EXPECT(kill(999999), -ESRCH);

    /* A real child: argument passing and exit code. */
    const char *child_argv[] = { "args", "one", "two" };
    int64_t pid = spawn("args", child_argv, 3);
    EXPECT(pid > 0, 1);
    int code = -1;
    /* A bad pointer for the exit code: the child stays collectable. */
    EXPECT(wait_child(pid, (int *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(wait_child(pid, &code), pid);
    EXPECT(code, 3);
    EXPECT(wait_child(pid, &code), -ECHILD);      /* already collected */

    /* Kill a child that would run forever. */
    const char *spin_argv[] = { "spin", "sleep" };
    pid = spawn("spin", spin_argv, 2);
    EXPECT(pid > 0, 1);
    /* Not finished: WAIT_NO_HANG says so instead of waiting. */
    EXPECT(wait_child_no_hang(pid, &code), -EAGAIN);
    EXPECT(syscall3(SYS_WAIT, pid, &code, 0x80), -EINVAL);    /* unknown flag */
    EXPECT(kill(pid), 0);
    EXPECT(wait_child(pid, &code), pid);
    EXPECT(code, EXIT_KILLED);

    /* WAIT_NO_HANG collects a child that has finished. */
    pid = spawn("args", child_argv, 3);
    EXPECT(pid > 0, 1);
    int64_t got = -EAGAIN;
    for (int i = 0; i < 500 && got == -EAGAIN; i++) {
        got = wait_child_no_hang(pid, &code);
        if (got == -EAGAIN)
            sleep_ms(2);
    }
    EXPECT(got, pid);
    EXPECT(code, 3);
}

static void test_handles(void)
{
    EXPECT(handle_close(-1), -EBADF);
    EXPECT(handle_close(64), -EBADF);
    EXPECT(handle_close(5), -EBADF);
    EXPECT(shm_create(0), -EINVAL);
    EXPECT(shm_create((size_t)1 << 40), -EINVAL);

    int err;
    EXPECT(shm_map(7, MAP_READ, &err) == NULL && err == -EBADF, 1);
    int port = port_create();
    EXPECT(port >= 0, 1);
    EXPECT(shm_map(port, MAP_READ, &err) == NULL && err == -EBADF, 1);  /* wrong type */

    /* Names. */
    EXPECT(port_publish(port, (const char *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(port_publish(port, ""), -EINVAL);
    EXPECT(port_publish(port, "a-name-that-is-much-too-long-for-a-port"), -EINVAL);
    EXPECT(port_lookup("nobody-has-this-name"), -ENOENT);

    /* Messages. */
    char buffer[PORT_MESSAGE_MAX + 1];
    struct port_message_info info;
    EXPECT(port_send(port, buffer, PORT_MESSAGE_MAX + 1, NO_HANDLE, 0), -EMSGSIZE);
    EXPECT(port_send(port, (void *)KERNEL_ADDRESS, 8, NO_HANDLE, 0), -EFAULT);
    EXPECT(port_send(port, buffer, 8, 42, RIGHT_SEND), -EBADF);   /* bad attachment */
    EXPECT(port_receive(port, buffer, sizeof buffer, &info, 0), -ETIMEDOUT);
    uint64_t before = uptime_ms();
    EXPECT(port_receive(port, buffer, sizeof buffer, &info, 30), -ETIMEDOUT);
    EXPECT(uptime_ms() - before >= 30, 1);

    /* A message that doesn't fit stays in the queue. */
    EXPECT(port_send(port, "hello", 5, NO_HANDLE, 0), 0);
    EXPECT(port_receive(port, buffer, 2, &info, 0), -EMSGSIZE);
    EXPECT(info.size, 5);
    EXPECT(port_receive(port, (void *)KERNEL_ADDRESS, 16, &info, 0), -EFAULT);
    EXPECT(port_receive(port, buffer, sizeof buffer, (void *)KERNEL_ADDRESS, 0), -EFAULT);
    EXPECT(port_receive(port, buffer, sizeof buffer, &info, 0), 5);
    EXPECT(info.sender_pid, getpid());
    EXPECT(info.handle, NO_HANDLE);

    /* The queue has a limit. */
    int sent = 0;
    while (port_send(port, "x", 1, NO_HANDLE, 0) == 0)
        sent++;
    EXPECT(sent, PORT_QUEUE_MAX);
    EXPECT(port_send(port, "x", 1, NO_HANDLE, 0), -EAGAIN);

    /* Rights: a lookup handle can send but not receive or publish. */
    EXPECT(port_publish(port, "syscalltest-port"), 0);
    EXPECT(port_publish(port, "syscalltest-port"), -EBUSY);     /* already has a name */
    int other = port_create();
    EXPECT(port_publish(other, "syscalltest-port"), -EEXIST);
    int sender = port_lookup("syscalltest-port");
    EXPECT(sender >= 0, 1);
    EXPECT(port_receive(sender, buffer, sizeof buffer, &info, 0), -EPERM);
    EXPECT(port_publish(sender, "another-name"), -EPERM);

    /* Closing the receiving handle kills the port: senders get EPIPE,
     * and the name disappears. */
    EXPECT(handle_close(port), 0);
    EXPECT(port_send(sender, "x", 1, NO_HANDLE, 0), -EPIPE);
    EXPECT(port_lookup("syscalltest-port"), -ENOENT);
    EXPECT(handle_close(sender), 0);
    EXPECT(handle_close(sender), -EBADF);
    EXPECT(handle_close(other), 0);

    /* The handle table has a limit too. */
    int handles[140];
    int opened = 0;
    for (; opened < 140; opened++) {
        handles[opened] = port_create();
        if (handles[opened] < 0)
            break;
    }
    EXPECT(opened < 140 && handles[opened] == -EMFILE, 1);
    for (int i = 0; i < opened; i++)
        EXPECT(handle_close(handles[i]), 0);
}

static void test_shared_memory(void)
{
    int err;
    int shm = shm_create(10000);
    EXPECT(shm >= 0, 1);
    uint8_t *a = shm_map(shm, MAP_READ | MAP_WRITE, &err);
    uint8_t *b = shm_map(shm, MAP_READ, &err);
    EXPECT(a != NULL && b != NULL && a != b, 1);
    if (a && b) {
        a[0] = 42;
        a[9999] = 7;
        EXPECT(b[0], 42);                  /* the same memory, twice */
        EXPECT(b[9999], 7);
    }
    EXPECT(shm_map(shm, 4, &err) == NULL && err == -EINVAL, 1);   /* unknown flag */
    /* Its size, before anyone maps it (K263): whole pages, what a mapping
     * covers. */
    EXPECT(shm_size(shm), 12288);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_SHM_SIZE, shm, 1, 0), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_SHM_SIZE, shm, 0, 1), -EINVAL);
    /* The memory outlives the handle while it's mapped. */
    EXPECT(handle_close(shm), 0);
    EXPECT(shm_size(shm), -EBADF);                  /* closed */
    if (a && b) {
        a[1] = 1;
        EXPECT(b[1], 1);
        EXPECT(memory_unmap(a), 0);
        EXPECT(memory_unmap(b), 0);
    }

    /* Send a read-only copy of a handle to ourselves: the received
     * handle can map for reading, but not for writing. */
    shm = shm_create(4096);
    int port = port_create();
    EXPECT(port_send(port, "s", 1, shm, RIGHT_READ | RIGHT_TRANSFER), 0);
    char buffer[8];
    struct port_message_info info;
    EXPECT(port_receive(port, buffer, sizeof buffer, &info, 0), 1);
    EXPECT(info.handle >= 0 && info.handle != shm, 1);
    EXPECT(shm_map(info.handle, MAP_READ | MAP_WRITE, &err) == NULL && err == -EPERM, 1);
    EXPECT(shm_size(info.handle), 4096);           /* read-only: the size all the same */
    void *view = shm_map(info.handle, MAP_READ, &err);
    EXPECT(view != NULL, 1);
    memory_unmap(view);
    /* Without TRANSFER it can't be passed on. */
    int read_only = info.handle;
    EXPECT(port_send(port, "s", 1, read_only, RIGHT_READ), 0);
    EXPECT(port_receive(port, buffer, sizeof buffer, &info, 0), 1);
    EXPECT(port_send(port, "s", 1, info.handle, RIGHT_READ), -EPERM);
    EXPECT(handle_close(info.handle), 0);
    EXPECT(handle_close(read_only), 0);
    /* Bad handles, and handles to other things than shared memory. */
    EXPECT(shm_size(-1), -EBADF);
    EXPECT(shm_size(64), -EBADF);
    EXPECT(shm_size(1 << 30), -EBADF);
    EXPECT(shm_size(read_only), -EBADF);            /* closed just now */
    EXPECT(shm_size(port), -EBADF);                 /* a port */
    int file = file_open("/", FILE_READ | FILE_DIRECTORY);
    EXPECT(file >= 0, 1);
    EXPECT(shm_size(file), -EBADF);                 /* a folder */
    handle_close(file);
    int ends[2];
    if (pipe_create(ends, 0) == 0) {
        EXPECT(shm_size(ends[0]), -EBADF);          /* a pipe */
        handle_close(ends[0]);
        handle_close(ends[1]);
    }
    /* A port's RECEIVE right can never be given away. */
    EXPECT(port_send(port, "p", 1, port, RIGHT_SEND | RIGHT_RECEIVE | RIGHT_TRANSFER), 0);
    EXPECT(port_receive(port, buffer, sizeof buffer, &info, 0), 1);
    EXPECT(port_receive(info.handle, buffer, sizeof buffer, &info, 0), -EPERM);
    EXPECT(handle_close(info.handle), 0);
    EXPECT(handle_close(port), 0);
    EXPECT(handle_close(shm), 0);
}

/* SYS_HANDLE_WAIT: bad arguments, then what it reports for ports. */
static void test_handle_wait(void)
{
    struct handle_wait w[2];
    memset(w, 0, sizeof w);
    EXPECT(handle_wait(w, 0, 0), -EINVAL);
    EXPECT(handle_wait(w, HANDLE_WAIT_MAX + 1, 0), -EINVAL);
    EXPECT(handle_wait((struct handle_wait *)KERNEL_ADDRESS, 1, 0), -EFAULT);
    EXPECT(handle_wait((struct handle_wait *)UNMAPPED, 1, 0), -EFAULT);
    EXPECT(handle_wait((struct handle_wait *)NONCANONICAL, 1, 0), -EFAULT);
    w[0].handle = 0;
    w[0].reserved = 1;
    EXPECT(handle_wait(w, 1, 0), -EINVAL);
    w[0].reserved = 0;
    w[0].wanted = 0x80;                 /* not a known condition */
    EXPECT(handle_wait(w, 1, 0), -EINVAL);

    /* A handle that doesn't exist is reported, not an error. */
    w[0].handle = 999;
    w[0].wanted = HANDLE_READABLE;
    EXPECT(handle_wait(w, 1, TIMEOUT_FOREVER), 1);
    EXPECT(w[0].ready, HANDLE_INVALID);

    /* An empty port: nothing ready; the timeout is honoured. */
    int port = port_create();
    EXPECT(port >= 0, 1);
    w[0].handle = port;
    w[0].wanted = HANDLE_READABLE;
    EXPECT(handle_wait(w, 1, 0), 0);
    uint64_t before = uptime_ms();
    EXPECT(handle_wait(w, 1, 30), 0);
    EXPECT(uptime_ms() - before >= 30, 1);
    EXPECT(w[0].ready, 0);

    /* A message makes it readable, and only the entry that has one. */
    int sender = port_lookup("nonexistent-port");
    EXPECT(sender, -ENOENT);
    EXPECT(port_publish(port, "syscalltest-wait"), 0);
    sender = port_lookup("syscalltest-wait");
    EXPECT(sender >= 0, 1);
    int quiet = port_create();
    EXPECT(quiet >= 0, 1);
    EXPECT(port_send(sender, "x", 1, NO_HANDLE, 0), 0);
    w[0].handle = quiet;
    w[0].wanted = HANDLE_READABLE;
    w[1].handle = port;
    w[1].wanted = HANDLE_READABLE;
    w[1].ready = 0xdead;                /* overwritten */
    EXPECT(handle_wait(w, 2, TIMEOUT_FOREVER), 1);
    EXPECT(w[0].ready, 0);
    EXPECT(w[1].ready, HANDLE_READABLE);
    /* Without asking for READABLE, a waiting message is not reported. */
    w[1].wanted = 0;
    EXPECT(handle_wait(&w[1], 1, 0), 0);

    /* A send handle hangs up when the receiver closes its port. */
    w[0].handle = sender;
    w[0].wanted = HANDLE_READABLE;      /* never true for a send handle */
    EXPECT(handle_wait(w, 1, 0), 0);
    EXPECT(handle_close(port), 0);
    EXPECT(handle_wait(w, 1, TIMEOUT_FOREVER), 1);
    EXPECT(w[0].ready, HANDLE_HUNG_UP);
    EXPECT(handle_close(sender), 0);
    EXPECT(handle_close(quiet), 0);

    /* SYS_POWER refuses nonsense (we don't try a real one here!), and so
     * does power(), the library's way through initk, before it asks
     * anyone. */
    EXPECT(power_syscall(0), -EINVAL);
    EXPECT(power_syscall(3), -EINVAL);
    EXPECT(power_syscall(UINT32_MAX), -EINVAL);
    EXPECT(power(0), -EINVAL);
    EXPECT(power(3), -EINVAL);
    EXPECT(power(UINT32_MAX), -EINVAL);
}

/* SYS_SYSTEM_INFO: plausible numbers, and bad pointers refused. */
static void test_system_info(void)
{
    struct system_info info;
    EXPECT(system_info(&info), 0);
    EXPECT(info.ram_managed > 0, 1);
    EXPECT(info.ram_available <= info.ram_managed, 1);
    EXPECT(info.ram_managed <= info.ram_reported, 1);
    EXPECT(info.ram_reserved > 0, 1);           /* the kernel image, at least */
    EXPECT(info.ram_peak_used >= info.ram_managed - info.ram_available, 1);
    EXPECT(info.kernel_heap_peak >= info.kernel_heap, 1);
    EXPECT(info.own_memory > 0, 1);             /* at least our stack */
    EXPECT(info.processes >= 1, 1);             /* at least us */
    EXPECT(info.uptime_ms > 0, 1);
    EXPECT(system_info((struct system_info *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(system_info((struct system_info *)UNMAPPED), -EFAULT);
    EXPECT(system_info((struct system_info *)0x400000), -EFAULT);   /* read-only code */
}

/*
 * The task manager's calls: SYS_PROCESS_LIST, SYS_CPU_STATS and
 * SYS_PROCESS_END. Plausible contents, then every bad argument. Ending a
 * program that is NOT our child needs the foreground, which this test
 * doesn't have: the kernel test (src/proc/taskman_test.c) covers that,
 * through `syscalltest end PID` below.
 */
static void test_task_manager(void)
{
    static struct process_entry list[PROCESS_LIST_MAX];
    long count = process_list(list, PROCESS_LIST_MAX);
    EXPECT(count >= 1, 1);
    bool found_self = false;
    for (long i = 0; i < count; i++) {
        if (i > 0)
            EXPECT(list[i].pid > list[i - 1].pid, 1);     /* pid order, no repeats */
        /* root, user, or a service account (accountk runs as 101) */
        EXPECT(list[i].uid == 0 || list[i].uid == 1000 ||
               (list[i].uid >= 100 && list[i].uid <= 999), 1);
        EXPECT(strnlen(list[i].name, sizeof list[i].name) < sizeof list[i].name, 1);
        if (list[i].pid != getpid())
            continue;
        found_self = true;
        EXPECT(strcmp(list[i].name, "syscalltest"), 0);
        EXPECT(list[i].state, PROCESS_ENTRY_RUNNING);
        EXPECT(list[i].threads, 1);
        EXPECT(list[i].memory_bytes > 0, 1);            /* at least our stack */
        EXPECT(list[i].start_ms <= uptime_ms(), 1);
        EXPECT((list[i].flags & PROCESS_ENTRY_SYSTEM) != 0, 1);    /* from /bin */
    }
    EXPECT(found_self, 1);
    /* A smaller buffer gets exactly that many; a huge `max` is capped. */
    EXPECT(process_list(list, 1), 1);
    EXPECT(process_list(list, (size_t)-1) >= 1, 1);
    EXPECT(process_list(list, 0), -EINVAL);
    EXPECT(process_list(NULL, 4), -EFAULT);
    EXPECT(process_list((struct process_entry *)KERNEL_ADDRESS, 4), -EFAULT);
    EXPECT(process_list((struct process_entry *)UNMAPPED, 4), -EFAULT);
    EXPECT(process_list((struct process_entry *)NONCANONICAL, 4), -EFAULT);
    EXPECT(process_list((struct process_entry *)0x400000, 4), -EFAULT);  /* read-only */

    static struct cpu_stats cpus[CPU_STATS_MAX];
    long cpu_count = cpu_stats(cpus, CPU_STATS_MAX);
    EXPECT(cpu_count >= 1, 1);
    for (long i = 0; i < cpu_count; i++) {
        EXPECT(cpus[i].idle_ticks <= cpus[i].total_ticks, 1);
        EXPECT(cpus[i].ticks_per_second, 1000);
        EXPECT(cpus[i].reserved, 0);
    }
    EXPECT(cpus[0].index, 0);
    EXPECT(cpu_stats(cpus, 1), 1);
    EXPECT(cpu_stats(cpus, (size_t)-1), cpu_count);
    EXPECT(cpu_stats(cpus, 0), -EINVAL);
    EXPECT(cpu_stats((struct cpu_stats *)KERNEL_ADDRESS, 4), -EFAULT);
    EXPECT(cpu_stats((struct cpu_stats *)UNMAPPED, 4), -EFAULT);
    EXPECT(cpu_stats((struct cpu_stats *)0x400000, 4), -EFAULT);

    /* Ending: not ourselves, not what doesn't exist. */
    EXPECT(process_end(getpid()), -EINVAL);
    EXPECT(process_end(999999), -ESRCH);
    EXPECT(process_end(0), -ESRCH);
    EXPECT(process_end(-5), -ESRCH);
    /* Our own child, even from the background. */
    const char *spin_argv[] = { "spin", "sleep" };
    int64_t pid = spawn("spin", spin_argv, 2);
    EXPECT(pid > 0, 1);
    EXPECT(process_end(pid), 0);
    /* Wait until it has finished but is not yet collected: it is listed
     * as FINISHED, killed - and can't be ended again ("already ended"). */
    bool finished = false;
    for (int i = 0; i < 500 && !finished; i++) {
        long n = process_list(list, PROCESS_LIST_MAX);
        for (long j = 0; j < n; j++)
            if (list[j].pid == pid && list[j].state == PROCESS_ENTRY_FINISHED) {
                finished = true;
                EXPECT(list[j].exit_code, EXIT_KILLED);
                EXPECT(list[j].threads, 0);
            }
        if (!finished)
            sleep_ms(2);
    }
    EXPECT(finished, 1);
    EXPECT(process_end(pid), -ESRCH);
    int code = 0;
    EXPECT(wait_child(pid, &code), pid);
    EXPECT(code, EXIT_KILLED);
    EXPECT(process_end(pid), -ESRCH);               /* collected: gone */

    /* SYS_STATS (abi/stats.h): read-only, but every pointer is checked. */
    static struct memory_stats memory;
    EXPECT(stats_memory(&memory), 0);
    EXPECT(memory.managed > 0, 1);
    EXPECT(memory.available <= memory.managed, 1);
    EXPECT(memory.largest_free <= memory.available, 1);
    EXPECT(memory.programs > 0, 1);                 /* at least this program */
    EXPECT(stats_memory(NULL), -EFAULT);
    EXPECT(stats_memory((struct memory_stats *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(stats_memory((struct memory_stats *)NONCANONICAL), -EFAULT);
    EXPECT(stats_memory((struct memory_stats *)0x400000), -EFAULT);    /* read-only */
    EXPECT((int)syscall3(SYS_STATS, STATS_MEMORY, &memory, 1), -EINVAL);
    EXPECT((int)syscall5(SYS_STATS, STATS_MEMORY, (uint64_t)&memory, 0, 1, 0), -EINVAL);
    EXPECT((int)syscall3(SYS_STATS, 99, &memory, 0), -EINVAL);
    EXPECT((int)syscall3(SYS_STATS, (uint64_t)-1, &memory, 0), -EINVAL);

    static struct sched_summary sched;
    EXPECT(stats_sched(&sched), 0);
    EXPECT(sched.cpus >= 1, 1);
    EXPECT(sched.timer_hz, 1000);
    EXPECT(sched.threads >= 1, 1);
    EXPECT(sched.context_switches > 0, 1);
    EXPECT(stats_sched((struct sched_summary *)UNMAPPED), -EFAULT);
    EXPECT((int)syscall3(SYS_STATS, STATS_SCHED, &sched, 5), -EINVAL);

    /* STATS_THREADS (K145): the kernel's threads, named; never ours. */
    static struct kernel_thread_entry kthreads[KERNEL_THREADS_MAX];
    long kthread_count = kernel_threads(NULL, 0);   /* max 0: just count */
    EXPECT(kthread_count >= 1, 1);
    long kthread_n = kernel_threads(kthreads, KERNEL_THREADS_MAX);
    EXPECT(kthread_n >= 1, 1);
    bool names_ok = true, ours = false;
    for (long i = 0; i < kthread_n && i < KERNEL_THREADS_MAX; i++) {
        const struct kernel_thread_entry *k = &kthreads[i];
        if (strnlen(k->name, sizeof k->name) >= sizeof k->name || k->name[0] == '\0' ||
            k->state > KERNEL_THREAD_WAITING || k->reserved != 0 || k->id == 0)
            names_ok = false;
        if (strcmp(k->name, "syscalltest") == 0)
            ours = true;
    }
    EXPECT(names_ok, 1);
    EXPECT(ours, 0);                                /* a program's thread is not listed */
    EXPECT(kernel_threads(kthreads, 1) >= 1, 1);    /* a small buffer: the count all the same */
    EXPECT(kernel_threads((struct kernel_thread_entry *)UNMAPPED, 4), -EFAULT);
    EXPECT(kernel_threads((struct kernel_thread_entry *)KERNEL_ADDRESS, 4), -EFAULT);
    EXPECT(kernel_threads((struct kernel_thread_entry *)0x400000, 4), -EFAULT);
    EXPECT((int)syscall5(SYS_STATS, STATS_THREADS, (uint64_t)kthreads, 4, 1, 0), -EINVAL);

    static struct process_details details;
    EXPECT(process_details(getpid(), &details), 0);
    EXPECT(details.pid, getpid());
    EXPECT(strcmp(details.path, "/bin/syscalltest"), 0);
    EXPECT(strncmp(details.command_line, "syscalltest", 11), 0);
    EXPECT(details.cwd[0], '/');                    /* our own: not hidden */
    EXPECT(details.private_bytes > 0, 1);
    EXPECT(details.flags & PROCESS_DETAIL_FINISHED, 0);
    EXPECT(process_details(999999, &details), -ESRCH);
    EXPECT(process_details(0, &details), -ESRCH);
    EXPECT(process_details(-1, &details), -ESRCH);
    EXPECT(process_details(getpid(), NULL), -EFAULT);
    EXPECT(process_details(getpid(), (struct process_details *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(process_details(getpid(), (struct process_details *)0x400000), -EFAULT);
    /* STATS_SUBJECT: who the kernel says a program is */
    static char subject[STATS_SUBJECT_MAX];
    memset(subject, 'x', sizeof subject);
    EXPECT(process_subject(getpid(), subject), 0);
    EXPECT(strcmp(subject, "bin:syscalltest"), 0);
    EXPECT(subject[sizeof subject - 1], 0);         /* the rest zeroed */
    EXPECT(process_subject(999999, subject), -ESRCH);
    EXPECT(process_subject(0, subject), -ESRCH);
    EXPECT(process_subject(-1, subject), -ESRCH);
    EXPECT(process_subject(getpid(), NULL), -EFAULT);
    EXPECT(process_subject(getpid(), (char *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(process_subject(getpid(), (char *)0x400000), -EFAULT);

    /* SYS_DISK's DISK_IO: the whole disks' traffic counters. */
    static struct disk_io disks[DISK_MAX];
    long disk_count = disk_io(NULL, 0);             /* max 0: just count */
    EXPECT(disk_count >= 0, 1);
    EXPECT(disk_io(disks, DISK_MAX), disk_count);
    for (long i = 0; i < disk_count && i < DISK_MAX; i++) {
        EXPECT(strnlen(disks[i].name, sizeof disks[i].name) < sizeof disks[i].name, 1);
        EXPECT(disks[i].reserved[0] | disks[i].reserved[1], 0);
    }
    EXPECT(disk_io(disks, (size_t)-1), disk_count);  /* a huge max is capped */
    if (disk_count > 0) {
        EXPECT(disk_io((struct disk_io *)KERNEL_ADDRESS, 1), -EFAULT);
        EXPECT(disk_io((struct disk_io *)0x400000, 1), -EFAULT);
    }
}

/* SYS_SECURITY (execution control, the security log, the service's own
 * calls) and the login calls added with it. Nothing here changes the
 * policy: every allow/disallow is one the kernel must refuse. */
static void test_security(void)
{
    static struct security_status st;
    static struct security_place places[SECURITY_PLACES_MAX];
    static struct security_event events[4];
    static struct security_request request;
    EXPECT(security_status(&st), 0);
    EXPECT(security_status(NULL), -EFAULT);
    EXPECT(security_status((struct security_status *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(security_status((struct security_status *)0x400000), -EFAULT);  /* read-only */
    long count = security_places(NULL, 0);          /* max 0: just count */
    EXPECT(count >= 0 && count <= SECURITY_PLACES_MAX, 1);
    EXPECT(security_places(places, (size_t)-1), count);        /* capped */
    /* A bad buffer fails even when there is nothing to copy. */
    EXPECT(security_places((struct security_place *)KERNEL_ADDRESS, 1), -EFAULT);
    EXPECT(security_places((struct security_place *)NONCANONICAL, 2), -EFAULT);

    EXPECT(security_check_exec("/bin/hello"), 0);
    EXPECT(security_check_exec("/tmp"), -EUNTRUSTED);          /* not /bin */
    EXPECT(security_check_exec("/bin/no-such-program"), -ENOENT);
    EXPECT(security_check_exec((const char *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(security_check_exec(NULL), -EFAULT);

    /* Root decides the policy; anyone else is refused before the
     * arguments are even looked at. */
    bool root = security_events(events, 1, 0) != -EPERM;
    int64_t denied = root ? 0 : -EPERM;
    EXPECT(security_allow((const char *)KERNEL_ADDRESS, 0), root ? -EFAULT : -EPERM);
    EXPECT(security_allow("/", 0), root ? -EINVAL : -EPERM);   /* = execpolicy=off */
    EXPECT(security_allow("/bin", 0x80000000u), root ? -EINVAL : -EPERM);
    EXPECT(security_allow("/no/such/folder", 0), root ? -ENOENT : -EPERM);
    EXPECT(security_disallow("/never/allowed"), root ? -ENOENT : -EPERM);
    EXPECT(security_disallow(NULL), root ? -EFAULT : -EPERM);
    EXPECT(security_events((struct security_event *)KERNEL_ADDRESS, 1, 0),
           root ? -EFAULT : -EPERM);
    EXPECT(security_events((struct security_event *)0x400000, 2, 0), root ? -EFAULT : -EPERM);
    EXPECT(security_events(events, 0, 0), denied);             /* max 0: nothing */
    EXPECT(security_events(events, 4, (uint64_t)-1), denied);  /* nothing newer */

    static char long_line[SECURITY_REPORT_MAX + 8];
    memset(long_line, 'x', sizeof long_line - 1);
    EXPECT(security_report(NULL), -EFAULT);
    EXPECT(security_report((const char *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(security_report(""), -EINVAL);
    EXPECT(security_report(long_line), -EINVAL);

    /* Only the protected service may take or finish the kernel's work. */
    EXPECT(security_service_wait(&request, 0), -EPERM);
    EXPECT(security_service_wait((struct security_request *)KERNEL_ADDRESS, 0), -EPERM);
    EXPECT(security_service_done(1, 0), -EPERM);
    EXPECT(syscall2(SYS_SECURITY, 99, 0), -EINVAL);
    EXPECT(syscall2(SYS_SECURITY, (uint64_t)-1, 0), -EINVAL);

    /* The login screen's own calls: not for anyone else. */
    EXPECT(login_wait("root"), -EPERM);
    EXPECT(login_wait((const char *)KERNEL_ADDRESS), -EPERM);
    EXPECT(login_change("root", "toor", "new-password"), -EPERM);
    EXPECT(login_change((const char *)KERNEL_ADDRESS, NULL, NULL), -EPERM);

    /* The secure screen's (docs/SERVICES.md section 14): only the one the
     * kernel started may draw over the desktop, read the keys there, ask
     * why it runs or unlock; only the session's desktop may lock. */
    struct login_info secure_info;
    EXPECT(display_open_flags(DISPLAY_OPEN_SECURE, NULL), -EPERM);
    EXPECT(input_open_flags(INPUT_OPEN_SECURE), -EPERM);
    EXPECT(display_open_flags(0x80, NULL), -EINVAL);
    EXPECT(input_open_flags(0x80), -EINVAL);
    EXPECT(login_secure_info(&secure_info), -EPERM);
    EXPECT(login_unlock("toor"), -EPERM);
    EXPECT(login_unlock((const char *)KERNEL_ADDRESS), -EPERM);
    EXPECT(login_lock(), -EPERM);
}

/* SYS_THREAD, SYS_FUTEX, SYS_SCHED (abi/thread.h): every bad argument
 * gets its own answer, and nothing is started by a refused call. */
static void test_threads(void)
{
    static _Alignas(16) uint8_t stack[4096];
    uint64_t top = (uint64_t)(uintptr_t)(stack + sizeof stack);
    uint64_t entry = (uint64_t)(uintptr_t)&test_basic;  /* never runs: every call fails */

    EXPECT(syscall1(SYS_THREAD, 99), -EINVAL);
    /* THREAD_CREATE (entry, argument, stack_top, tls) */
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, 0, 0, top, 0), -EINVAL);
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, KERNEL_ADDRESS, 0, top, 0), -EINVAL);
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, NONCANONICAL, 0, top, 0), -EINVAL);
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, entry, 0, 0, 0), -EINVAL);
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, entry, 0, top - 8, 0), -EINVAL);  /* misaligned */
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, entry, 0, KERNEL_ADDRESS, 0), -EINVAL);
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, entry, 0, NONCANONICAL, 0), -EINVAL);
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, entry, 0, top, KERNEL_ADDRESS), -EINVAL);
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, entry, 0, top, NONCANONICAL), -EINVAL);
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, entry, 0, 0x2000, 0), -EFAULT);   /* unmapped */
    EXPECT(syscall5(SYS_THREAD, THREAD_CREATE, entry, 0, 0x401000, 0), -EFAULT); /* code: read-only */
    /* THREAD_JOIN (handle, int *code, timeout) */
    EXPECT(syscall4(SYS_THREAD, THREAD_JOIN, 99, 0, 0), -EBADF);
    EXPECT(syscall4(SYS_THREAD, THREAD_JOIN, -1, 0, 0), -EBADF);
    EXPECT(syscall4(SYS_THREAD, THREAD_JOIN, 0x100000000ull, 0, 0), -EBADF);
    EXPECT(syscall4(SYS_THREAD, THREAD_JOIN, 0, KERNEL_ADDRESS, 0), -EFAULT);
    int shm = shm_create(4096);
    EXPECT(shm >= 0, 1);
    EXPECT(syscall4(SYS_THREAD, THREAD_JOIN, shm, 0, 0), -EBADF);   /* not a thread */
    EXPECT(syscall2(SYS_THREAD, THREAD_DETACH, shm), -EBADF);
    EXPECT(handle_close(shm), 0);
    EXPECT(syscall2(SYS_THREAD, THREAD_DETACH, 99), -EBADF);
    EXPECT(syscall1(SYS_THREAD, THREAD_SELF) > 0, 1);
    EXPECT(syscall2(SYS_THREAD, THREAD_SET_TLS, KERNEL_ADDRESS), -EINVAL);
    EXPECT(syscall2(SYS_THREAD, THREAD_SET_TLS, NONCANONICAL), -EINVAL);
    /* THREAD_EXIT with a bad unmap address: refused, the thread goes on. */
    EXPECT(syscall3(SYS_THREAD, THREAD_EXIT, 0, 0x1000), -EINVAL);

    /* SYS_FUTEX (op, address, a, b) */
    static volatile uint32_t word = 1;
    EXPECT(syscall4(SYS_FUTEX, 9, &word, 1, 0), -EINVAL);
    EXPECT(syscall4(SYS_FUTEX, FUTEX_WAIT, (uintptr_t)&word + 2, 1, 0), -EINVAL);
    EXPECT(syscall4(SYS_FUTEX, FUTEX_WAIT, KERNEL_ADDRESS, 1, 0), -EINVAL);
    EXPECT(syscall4(SYS_FUTEX, FUTEX_WAIT, 0x0000800000000000ull - 2, 1, 0), -EINVAL);
    EXPECT(syscall4(SYS_FUTEX, FUTEX_WAIT, 0x1000, 1, 0), -EFAULT);
    EXPECT(syscall4(SYS_FUTEX, FUTEX_WAIT, &word, 0x100000001ull, 0), -EINVAL);
    EXPECT(syscall4(SYS_FUTEX, FUTEX_WAIT, &word, 2, 0), -EAGAIN);
    EXPECT(syscall4(SYS_FUTEX, FUTEX_WAIT, &word, 1, 0), -ETIMEDOUT);
    EXPECT(syscall4(SYS_FUTEX, FUTEX_WAIT, entry & ~3ull, 0, 0) == -EAGAIN ||
           syscall4(SYS_FUTEX, FUTEX_WAIT, entry & ~3ull, 0, 0) == -ETIMEDOUT, 1); /* reading code is fine */
    EXPECT(syscall3(SYS_FUTEX, FUTEX_WAKE, (uintptr_t)&word + 1, 1), -EINVAL);
    EXPECT(syscall3(SYS_FUTEX, FUTEX_WAKE, KERNEL_ADDRESS, 1), -EINVAL);
    EXPECT(syscall3(SYS_FUTEX, FUTEX_WAKE, &word, 0), 0);
    EXPECT(syscall3(SYS_FUTEX, FUTEX_WAKE, 0x1000, 5), 0);      /* never read: nobody there */

    /* SYS_SCHED (op, pid, a) */
    EXPECT(syscall2(SYS_SCHED, 9, 0), -EINVAL);
    EXPECT(syscall2(SYS_SCHED, SCHED_GET_PRIORITY, 0), PRIORITY_NORMAL);
    EXPECT(syscall2(SYS_SCHED, SCHED_GET_PRIORITY, getpid()), PRIORITY_NORMAL);
    EXPECT(syscall2(SYS_SCHED, SCHED_GET_PRIORITY, 999999), -ESRCH);
    EXPECT(syscall2(SYS_SCHED, SCHED_GET_PRIORITY, -5), -ESRCH);
    EXPECT(syscall3(SYS_SCHED, SCHED_SET_PRIORITY, 0, 4), -EINVAL);
    EXPECT(syscall3(SYS_SCHED, SCHED_SET_PRIORITY, 0, (uint64_t)-1), -EINVAL);
    EXPECT(syscall3(SYS_SCHED, SCHED_SET_PRIORITY, 999999, PRIORITY_LOW), -ESRCH);
    EXPECT(syscall3(SYS_SCHED, SCHED_SET_PRIORITY, 0, PRIORITY_NORMAL), 0);
    EXPECT(syscall2(SYS_SCHED, SCHED_SUSPEND, 0), -EINVAL);
    EXPECT(syscall2(SYS_SCHED, SCHED_SUSPEND, getpid()), -EINVAL);
    EXPECT(syscall2(SYS_SCHED, SCHED_SUSPEND, 999999), -ESRCH);
    EXPECT(syscall2(SYS_SCHED, SCHED_RESUME, 999999), -ESRCH);
    EXPECT(syscall2(SYS_SCHED, SCHED_RESUME, getpid()), -EINVAL);
}

/* SYS_CLOCK (abi/clock.h): every bad argument, then the good ones. */
static void test_clock(void)
{
    uint64_t v = 0;
    /* (op, clock, out) */
    EXPECT(syscall3(SYS_CLOCK, 9, CLOCK_ID_MONOTONIC, &v), -EINVAL);
    EXPECT(syscall3(SYS_CLOCK, 0x100000000ull, CLOCK_ID_MONOTONIC, &v), -EINVAL);
    EXPECT(clock_get_ns(CLOCK_ID_COUNT, &v), -EINVAL);
    EXPECT(syscall3(SYS_CLOCK, CLOCK_OP_GET, (uint64_t)-1, &v), -EINVAL);
    EXPECT(syscall3(SYS_CLOCK, CLOCK_OP_GET, 0x100000001ull, &v), -EINVAL);
    EXPECT(clock_get_ns(CLOCK_ID_MONOTONIC, NULL), -EFAULT);
    EXPECT(clock_get_ns(CLOCK_ID_MONOTONIC, (uint64_t *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(clock_get_ns(CLOCK_ID_REALTIME, (uint64_t *)UNMAPPED), -EFAULT);
    EXPECT(clock_get_ns(CLOCK_ID_THREAD_CPU, (uint64_t *)NONCANONICAL), -EFAULT);
    EXPECT(clock_get_ns(CLOCK_ID_PROCESS_CPU, (uint64_t *)0x400000), -EFAULT);  /* our code */
    EXPECT(clock_resolution_ns(CLOCK_ID_COUNT, &v), -EINVAL);
    EXPECT(clock_resolution_ns(CLOCK_ID_MONOTONIC, (uint64_t *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(clock_resolution_ns(CLOCK_ID_MONOTONIC, (uint64_t *)0x400000), -EFAULT);
    /* (op, clock, flags, ns, remaining) */
    EXPECT(clock_sleep_ns(CLOCK_ID_PROCESS_CPU, 0, 1000, NULL), -EINVAL);
    EXPECT(clock_sleep_ns(CLOCK_ID_THREAD_CPU, 0, 1000, NULL), -EINVAL);
    EXPECT(clock_sleep_ns(CLOCK_ID_COUNT, 0, 1000, NULL), -EINVAL);
    EXPECT(syscall5(SYS_CLOCK, CLOCK_OP_SLEEP, (uint64_t)-1, 0, 1000, 0), -EINVAL);
    EXPECT(clock_sleep_ns(CLOCK_ID_MONOTONIC, 2, 1000, NULL), -EINVAL);
    EXPECT(syscall5(SYS_CLOCK, CLOCK_OP_SLEEP, CLOCK_ID_MONOTONIC, 1ull << 40, 1000, 0), -EINVAL);
    EXPECT(clock_sleep_ns(CLOCK_ID_MONOTONIC, 0, 1000, (uint64_t *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(clock_sleep_ns(CLOCK_ID_MONOTONIC, 0, 1000, (uint64_t *)UNMAPPED), -EFAULT);
    EXPECT(clock_sleep_ns(CLOCK_ID_MONOTONIC, 0, 1000, (uint64_t *)0x400000), -EFAULT);
    EXPECT(clock_sleep_ns(CLOCK_ID_MONOTONIC, 0, 1000, (uint64_t *)NONCANONICAL), -EFAULT);

    /* The clocks themselves. */
    uint64_t a = 0, b = 0, res = 0;
    EXPECT(clock_get_ns(CLOCK_ID_MONOTONIC, &a), 0);
    EXPECT(clock_get_ns(CLOCK_ID_MONOTONIC, &b), 0);
    EXPECT(b >= a && a > 0, 1);
    EXPECT(a / 1000000 <= uptime_ms() && uptime_ms() - a / 1000000 < 1000, 1);
    for (uint32_t clock = 0; clock < CLOCK_ID_COUNT; clock++) {
        EXPECT(clock_resolution_ns(clock, &res), 0);
        EXPECT(res >= 1 && res <= 1000000, 1);
    }
    uint64_t real = 0;
    int64_t seconds = 0;
    EXPECT(clock_get_ns(CLOCK_ID_REALTIME, &real), 0);
    EXPECT(unix_time(&seconds), 0);
    EXPECT(real > 1600000000ull * CLOCK_NS_PER_SECOND, 1);
    EXPECT((int64_t)(real / CLOCK_NS_PER_SECOND) <= seconds &&
           seconds - (int64_t)(real / CLOCK_NS_PER_SECOND) <= 1, 1);
    uint64_t thread_cpu = 0, process_cpu = 0;
    EXPECT(clock_get_ns(CLOCK_ID_THREAD_CPU, &thread_cpu), 0);
    EXPECT(clock_get_ns(CLOCK_ID_PROCESS_CPU, &process_cpu), 0);
    EXPECT(thread_cpu > 0 && process_cpu >= thread_cpu, 1);
    /* CPU time can't grow faster than the wall clock (one thread). */
    uint64_t wall0 = uptime_ns(), cpu0 = 0, cpu1 = 0;
    clock_get_ns(CLOCK_ID_THREAD_CPU, &cpu0);
    while (uptime_ns() - wall0 < 20000000ull)
        ;
    clock_get_ns(CLOCK_ID_THREAD_CPU, &cpu1);
    uint64_t wall = uptime_ns() - wall0;
    EXPECT(cpu1 > cpu0 && cpu1 - cpu0 <= wall + 1000000, 1);

    /* Sleeps: never shorter than asked; a past moment returns at once. */
    uint64_t left = 12345;
    uint64_t start = uptime_ns();
    EXPECT(clock_sleep_ns(CLOCK_ID_MONOTONIC, 0, 300000, &left), 0);
    EXPECT(uptime_ns() - start >= 300000, 1);
    EXPECT(left, 12345);                    /* only written on -EINTR */
    EXPECT(clock_sleep_ns(CLOCK_ID_MONOTONIC, 0, 0, NULL), 0);
    EXPECT(clock_sleep_ns(CLOCK_ID_MONOTONIC, CLOCK_SLEEP_ABSOLUTE, 5, NULL), 0);
    EXPECT(clock_sleep_ns(CLOCK_ID_REALTIME, CLOCK_SLEEP_ABSOLUTE, 5, NULL), 0);
    uint64_t until = uptime_ns() + 2000000;
    EXPECT(clock_sleep_ns(CLOCK_ID_MONOTONIC, CLOCK_SLEEP_ABSOLUTE, until, NULL), 0);
    EXPECT(uptime_ns() >= until, 1);
    EXPECT(clock_get_ns(CLOCK_ID_REALTIME, &real), 0);
    start = uptime_ns();
    EXPECT(clock_sleep_ns(CLOCK_ID_REALTIME, CLOCK_SLEEP_ABSOLUTE, real + 2000000, NULL), 0);
    EXPECT(uptime_ns() - start >= 1000000, 1);  /* the wall clock may step a little */
}

/* SYS_PIPE and SYS_SIGNAL (K2, K3): every bad argument. */
static void test_pipes_and_signals(void)
{
    /* SYS_PIPE (op, a, b) */
    EXPECT(syscall1(SYS_PIPE, 99), -EINVAL);
    EXPECT(syscall3(SYS_PIPE, PIPE_CREATE, KERNEL_ADDRESS, 0), -EFAULT);
    EXPECT(syscall3(SYS_PIPE, PIPE_CREATE, NONCANONICAL, 0), -EFAULT);
    EXPECT(syscall3(SYS_PIPE, PIPE_CREATE, UNMAPPED, 0), -EFAULT);
    EXPECT(syscall3(SYS_PIPE, PIPE_CREATE, 0x401000, 0), -EFAULT);     /* code: read-only */
    int32_t raw[2];
    EXPECT(syscall3(SYS_PIPE, PIPE_CREATE, raw, 2), -EINVAL);          /* unknown flag */
    EXPECT(syscall3(SYS_PIPE, PIPE_CREATE, raw, 1ull << 32), -EINVAL);
    EXPECT(syscall3(SYS_PIPE, PIPE_SET_FLAGS, 99, 0), -EBADF);
    EXPECT(syscall2(SYS_PIPE, PIPE_GET_FLAGS, -1), -EBADF);
    EXPECT(syscall2(SYS_PIPE, PIPE_AVAILABLE, 0x100000000ull), -EBADF);
    int shm = shm_create(4096);
    EXPECT(syscall2(SYS_PIPE, PIPE_GET_FLAGS, shm), -EBADF);           /* not a pipe */
    EXPECT(syscall2(SYS_PIPE, PIPE_AVAILABLE, shm), -EBADF);
    int ends[2];
    EXPECT(pipe_create(ends, 0), 0);
    EXPECT(syscall3(SYS_PIPE, PIPE_SET_FLAGS, ends[0], 2), -EINVAL);
    EXPECT(syscall2(SYS_PIPE, PIPE_GET_FLAGS, ends[0]), 0);
    EXPECT(file_read(ends[0], (void *)KERNEL_ADDRESS, 1), -EFAULT);
    EXPECT(file_write(ends[1], (void *)KERNEL_ADDRESS, 1), -EFAULT);
    EXPECT(file_write(ends[1], (void *)UNMAPPED, 1), -EFAULT);
    EXPECT(file_read(ends[1], raw, 1), -EBADF);                       /* the wrong end */
    EXPECT(file_write(ends[0], raw, 1), -EBADF);
    EXPECT(file_seek(ends[0], 0, 0), -ESPIPE);
    EXPECT(file_write(ends[1], raw, 0), 0);
    EXPECT(pipe_available(ends[0]), 0);
    /* PIPE_SPAWN (request) */
    EXPECT(syscall2(SYS_PIPE, PIPE_SPAWN, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall2(SYS_PIPE, PIPE_SPAWN, UNMAPPED), -EFAULT);
    const char *argv[] = { "hello" };
    struct pipe_spawn request = {
        .program = (uint64_t)(uintptr_t)"hello", .argv = (uint64_t)(uintptr_t)argv, .argc = 1,
        .std = { -1, -1, -1 }, .flags = 1,
    };
    EXPECT(syscall2(SYS_PIPE, PIPE_SPAWN, &request), -EINVAL);         /* unknown flag */
    request.flags = 0;
    request.std[0] = 99;
    EXPECT(syscall2(SYS_PIPE, PIPE_SPAWN, &request), -EBADF);          /* no such handle */
    request.std[0] = shm;
    EXPECT(syscall2(SYS_PIPE, PIPE_SPAWN, &request), -EBADF);          /* not a pipe or file */
    request.std[0] = ends[1];
    EXPECT(syscall2(SYS_PIPE, PIPE_SPAWN, &request), -EBADF);          /* input from a write end */
    request.std[0] = -1;
    request.std[2] = ends[0];
    EXPECT(syscall2(SYS_PIPE, PIPE_SPAWN, &request), -EBADF);          /* errors into a read end */
    request.std[2] = -1;
    request.program = KERNEL_ADDRESS;
    EXPECT(syscall2(SYS_PIPE, PIPE_SPAWN, &request), -EFAULT);
    request.program = (uint64_t)(uintptr_t)"no-such-program";
    EXPECT(syscall2(SYS_PIPE, PIPE_SPAWN, &request), -ENOENT);
    EXPECT(handle_close(ends[0]), 0);
    EXPECT(handle_close(ends[1]), 0);
    EXPECT(handle_close(shm), 0);

    /* SYS_SIGNAL (op, a, b, c) */
    EXPECT(syscall1(SYS_SIGNAL, 99), -EINVAL);
    struct signal_action action = {
        .handler = (uint64_t)(uintptr_t)&test_basic,        /* never runs */
        .restorer = (uint64_t)(uintptr_t)signal_restorer,
    };
    struct signal_action old;
    EXPECT(signal_action(0, &action, NULL), -EINVAL);
    EXPECT(signal_action(SIGNAL_MAX + 1, &action, NULL), -EINVAL);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_ACTION, (uint64_t)-1, &action, 0), -EINVAL);
    EXPECT(signal_action(SIGKILL, &action, NULL), -EINVAL);            /* can't be caught */
    action.handler = SIGNAL_IGNORE;
    EXPECT(signal_action(SIGKILL, &action, NULL), -EINVAL);            /* nor ignored */
    EXPECT(signal_action(SIGKILL, NULL, &old), 0);                     /* looking is fine */
    EXPECT(old.handler, SIGNAL_DEFAULT);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_ACTION, SIGUSR1, KERNEL_ADDRESS, 0), -EFAULT);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_ACTION, SIGUSR1, UNMAPPED, 0), -EFAULT);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_ACTION, SIGUSR1, 0, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_ACTION, SIGUSR1, 0, NONCANONICAL), -EFAULT);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_ACTION, SIGUSR1, 0, 0x401000), -EFAULT);   /* read-only */
    action.handler = (uint64_t)(uintptr_t)&test_basic;
    action.flags = 0x80;
    EXPECT(signal_action(SIGUSR1, &action, NULL), -EINVAL);            /* unknown flag */
    action.flags = 0;
    action.reserved = 1;
    EXPECT(signal_action(SIGUSR1, &action, NULL), -EINVAL);
    action.reserved = 0;
    action.handler = KERNEL_ADDRESS;
    EXPECT(signal_action(SIGUSR1, &action, NULL), -EINVAL);            /* not the program's */
    action.handler = NONCANONICAL;
    EXPECT(signal_action(SIGUSR1, &action, NULL), -EINVAL);
    action.handler = (uint64_t)(uintptr_t)&test_basic;
    action.restorer = 0;
    EXPECT(signal_action(SIGUSR1, &action, NULL), -EINVAL);            /* nowhere to return */
    action.restorer = KERNEL_ADDRESS;
    EXPECT(signal_action(SIGUSR1, &action, NULL), -EINVAL);
    EXPECT(signal_action(SIGUSR1, NULL, &old), 0);                     /* nothing was taken */
    EXPECT(old.handler, SIGNAL_DEFAULT);
    /* SIGNAL_MASK (how, const uint64_t *set, uint64_t *old) */
    uint64_t set = 0;
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_MASK, 3, &set, 0), -EINVAL);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_MASK, (uint64_t)-1, &set, 0), -EINVAL);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, KERNEL_ADDRESS, 0), -EFAULT);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, UNMAPPED, 0), -EFAULT);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, &set, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, &set, 0x401000), -EFAULT);
    EXPECT(syscall4(SYS_SIGNAL, SIGNAL_MASK, SIGNAL_BLOCK, 0, &set), 0);  /* just looking */
    EXPECT(set, 0);
    /* SIGNAL_ALTSTACK (const struct signal_stack *new, struct signal_stack *old) */
    static uint8_t alt[SIGNAL_STACK_MIN] __attribute__((aligned(16)));
    struct signal_stack ss = { .base = (uint64_t)(uintptr_t)alt, .size = sizeof alt };
    EXPECT(syscall3(SYS_SIGNAL, SIGNAL_ALTSTACK, KERNEL_ADDRESS, 0), -EFAULT);
    EXPECT(syscall3(SYS_SIGNAL, SIGNAL_ALTSTACK, UNMAPPED, 0), -EFAULT);
    EXPECT(syscall3(SYS_SIGNAL, SIGNAL_ALTSTACK, 0, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall3(SYS_SIGNAL, SIGNAL_ALTSTACK, 0, NONCANONICAL), -EFAULT);
    EXPECT(syscall3(SYS_SIGNAL, SIGNAL_ALTSTACK, 0, 0x401000), -EFAULT);   /* read-only */
    ss.flags = SIGNAL_STACK_ONSTACK | SIGNAL_STACK_DISABLE;
    EXPECT(signal_altstack(&ss, NULL), -EINVAL);                       /* both */
    ss.flags = 0x100;
    EXPECT(signal_altstack(&ss, NULL), -EINVAL);                       /* unknown flag */
    ss.flags = 0;
    ss.size = SIGNAL_STACK_MIN - 1;
    EXPECT(signal_altstack(&ss, NULL), -ENOMEM);                       /* too small */
    ss.size = sizeof alt;
    ss.base = KERNEL_ADDRESS;
    EXPECT(signal_altstack(&ss, NULL), -EINVAL);                       /* not the program's */
    ss.base = NONCANONICAL;
    EXPECT(signal_altstack(&ss, NULL), -EINVAL);
    ss.base = (uint64_t)(uintptr_t)alt;
    ss.size = UINT64_MAX;
    EXPECT(signal_altstack(&ss, NULL), -EINVAL);                       /* wraps around */
    EXPECT(signal_altstack(NULL, &ss), 0);                             /* nothing was taken */
    EXPECT(ss.flags, SIGNAL_STACK_DISABLE);
    ss = (struct signal_stack){ .base = (uint64_t)(uintptr_t)alt, .size = sizeof alt };
    EXPECT(signal_altstack(&ss, NULL), 0);                             /* the minimum is fine */
    ss.flags = SIGNAL_STACK_DISABLE;
    EXPECT(signal_altstack(&ss, NULL), 0);
    /* SIGNAL_SEND (pid, signal) / SIGNAL_SEND_THREAD (thread, signal) */
    EXPECT(signal_send(getpid(), SIGNAL_MAX + 1), -EINVAL);
    EXPECT(signal_send(getpid(), -1), -EINVAL);
    EXPECT(signal_send(999999, 0), -ESRCH);
    EXPECT(signal_send(-5, SIGUSR1), -ESRCH);
    EXPECT(signal_send(0, SIGUSR1), -ESRCH);
    EXPECT(signal_send(getpid(), 0), 0);                               /* "may I": yes */
    EXPECT(signal_send_thread(thread_self(), SIGNAL_MAX + 1), -EINVAL);
    EXPECT(signal_send_thread(999999, 0), -ESRCH);
    EXPECT(signal_send_thread(-1, SIGUSR1), -ESRCH);
    EXPECT(signal_send_thread(thread_self(), 0), 0);
    /* SIGNAL_PENDING (uint64_t *out) */
    EXPECT(syscall2(SYS_SIGNAL, SIGNAL_PENDING, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall2(SYS_SIGNAL, SIGNAL_PENDING, UNMAPPED), -EFAULT);
    EXPECT(syscall2(SYS_SIGNAL, SIGNAL_PENDING, 0x401000), -EFAULT);
    EXPECT(signal_pending(&set), 0);
    EXPECT(set, 0);
    /* SIGNAL_SUSPEND (const uint64_t *mask): a bad mask fails at once. */
    EXPECT(syscall2(SYS_SIGNAL, SIGNAL_SUSPEND, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall2(SYS_SIGNAL, SIGNAL_SUSPEND, 0), -EFAULT);
    /* SIGNAL_RETURN with no handler running: nothing to return from. */
    EXPECT(syscall2(SYS_SIGNAL, SIGNAL_RETURN, 0), -EINVAL);
}

/* SYS_MEMORY (abi/memory.h): every bad argument gets its own answer, and
 * a refused call changes nothing. */
static int64_t map_request(uint64_t address, uint64_t length, uint32_t prot, uint32_t flags,
                           int64_t handle, uint64_t offset)
{
    struct memory_map_request r = { address, length, prot, flags, handle, offset };
    return syscall2(SYS_MEMORY, MEMORY_MAP, &r);
}

static void test_memory(void)
{
    const uint32_t RW = MEMORY_READ | MEMORY_WRITE;
    const uint32_t ANON = MEMORY_PRIVATE | MEMORY_ANONYMOUS;
    EXPECT(syscall2(SYS_MEMORY, 99, 0), -EINVAL);
    EXPECT(syscall2(SYS_MEMORY, (uint64_t)-1, 0), -EINVAL);
    /* MEMORY_MAP (struct memory_map_request *) */
    EXPECT(syscall2(SYS_MEMORY, MEMORY_MAP, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall2(SYS_MEMORY, MEMORY_MAP, UNMAPPED), -EFAULT);
    EXPECT(syscall2(SYS_MEMORY, MEMORY_MAP, NONCANONICAL), -EFAULT);
    EXPECT(map_request(0, 4096, RW, MEMORY_ANONYMOUS, -1, 0), -EINVAL);   /* neither */
    EXPECT(map_request(0, 4096, RW, ANON | MEMORY_SHARED, -1, 0), -EINVAL); /* both */
    EXPECT(map_request(0, 4096, RW, ANON | 1u << 20, -1, 0), -EINVAL);    /* unknown flag */
    EXPECT(map_request(0, 4096, RW, MEMORY_SHARED | MEMORY_ANONYMOUS | MEMORY_ON_TOUCH, -1, 0),
           -EINVAL);                            /* on touch: private anonymous only (K586) */
    EXPECT(map_request(0x40000000, 4096, RW, ANON | MEMORY_FIXED | MEMORY_FIXED_NOREPLACE,
                       -1, 0), -EINVAL);
    EXPECT(map_request(0, 4096, 1u << 8, ANON, -1, 0), -EINVAL);          /* unknown prot */
    EXPECT(map_request(0, 4096, MEMORY_READ | MEMORY_EXEC, ANON, -1, 0), -EPERM);
    EXPECT(map_request(0, 0, RW, ANON, -1, 0), -EINVAL);
    EXPECT(map_request(0, MEMORY_MAP_MAX_BYTES + 1, RW, ANON, -1, 0), -EINVAL);
    EXPECT(map_request(0, (uint64_t)-4096, RW, ANON, -1, 0), -EINVAL);
    EXPECT(map_request(0x40000001, 4096, RW, ANON | MEMORY_FIXED, -1, 0), -EINVAL);
    EXPECT(map_request(KERNEL_ADDRESS, 4096, RW, ANON | MEMORY_FIXED, -1, 0), -EINVAL);
    EXPECT(map_request(NONCANONICAL, 4096, RW, ANON | MEMORY_FIXED, -1, 0), -EINVAL);
    EXPECT(map_request(0x0000800000000000ull - 4096, 8192, RW, ANON | MEMORY_FIXED, -1, 0),
           -EINVAL);                                                      /* past the top */
    EXPECT(map_request(0x400000, 4096, RW, ANON | MEMORY_FIXED, -1, 0), -EINVAL); /* our code */
    EXPECT(map_request(0, (uint64_t)3 << 30, RW, ANON, -1, 0), -ENOMEM);  /* more than allowed */
    /* File mappings: the handle. */
    EXPECT(map_request(0, 4096, MEMORY_READ, MEMORY_PRIVATE, -1, 0), -EBADF);
    EXPECT(map_request(0, 4096, MEMORY_READ, MEMORY_PRIVATE, 63, 0), -EBADF);
    EXPECT(map_request(0, 4096, MEMORY_READ, MEMORY_PRIVATE, 0x100000000ll, 0), -EBADF);
    int shm = shm_create(4096);
    EXPECT(map_request(0, 4096, MEMORY_READ, MEMORY_PRIVATE, shm, 0), -EBADF);  /* not a file */
    handle_close(shm);
    int dir = file_open("/", FILE_READ | FILE_DIRECTORY);
    EXPECT(dir >= 0, 1);
    EXPECT(map_request(0, 4096, MEMORY_READ, MEMORY_PRIVATE, dir, 0), -EINVAL);
    handle_close(dir);
    int ro = file_open("/bin/syscalltest", FILE_READ);
    EXPECT(ro >= 0, 1);
    EXPECT(map_request(0, 4096, MEMORY_READ, MEMORY_PRIVATE, ro, 100), -EINVAL); /* offset */
    EXPECT(map_request(0, 4096, MEMORY_READ, MEMORY_PRIVATE, ro, (uint64_t)-4096), -EINVAL);
    EXPECT(map_request(0, 4096, RW, MEMORY_SHARED, ro, 0), -EACCES);    /* read-only open */
    int64_t shared_ro = map_request(0, 4096, MEMORY_READ, MEMORY_SHARED, ro, 0);
    EXPECT(shared_ro > 0, 1);
    if (shared_ro > 0) {
        EXPECT(memory_protect((void *)shared_ro, 4096, RW), -EACCES);
        EXPECT(memory_unmap_range((void *)shared_ro, 4096), 0);
    }
    int wo = file_open("/tmp/syscalltest-map", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    EXPECT(wo >= 0, 1);
    EXPECT(map_request(0, 4096, MEMORY_READ, MEMORY_PRIVATE, wo, 0), -EACCES);   /* no read */
    handle_close(wo);
    file_delete("/tmp/syscalltest-map");
    /* A handle passed on without RIGHT_WRITE can't map shared-writable,
     * even though the file was opened for writing. */
    int port = port_create();
    int rw = file_open("/tmp/syscalltest-map", FILE_READ | FILE_WRITE | FILE_CREATE);
    EXPECT(port_send(port, "f", 1, rw, RIGHT_READ), 0);
    struct port_message_info info;
    char c;
    EXPECT(port_receive(port, &c, 1, &info, 0), 1);
    EXPECT(map_request(0, 4096, RW, MEMORY_SHARED, info.handle, 0), -EACCES);
    handle_close(info.handle);
    handle_close(rw);
    handle_close(port);
    file_delete("/tmp/syscalltest-map");

    /* A mapping to try the other operations on. */
    int64_t m = map_request(0, 4 * 4096, RW, ANON, -1, 0);
    EXPECT(m > 0, 1);
    uint64_t code = 0x400000;
    /* MEMORY_UNMAP (address, length) */
    EXPECT(syscall3(SYS_MEMORY, MEMORY_UNMAP, m + 1, 4096), -EINVAL);
    EXPECT(syscall3(SYS_MEMORY, MEMORY_UNMAP, m, 0), -EINVAL);
    EXPECT(syscall3(SYS_MEMORY, MEMORY_UNMAP, m, (uint64_t)-1), -EINVAL);
    EXPECT(syscall3(SYS_MEMORY, MEMORY_UNMAP, KERNEL_ADDRESS, 4096), -EINVAL);
    EXPECT(syscall3(SYS_MEMORY, MEMORY_UNMAP, NONCANONICAL, 4096), -EINVAL);
    EXPECT(syscall3(SYS_MEMORY, MEMORY_UNMAP, code, 4096), -EINVAL);
    EXPECT(syscall3(SYS_MEMORY, MEMORY_UNMAP, 0x7f0000000000ull, 4096), 0);  /* nothing there */
    /* MEMORY_PROTECT (address, length, protection) */
    EXPECT(syscall4(SYS_MEMORY, MEMORY_PROTECT, m + 1, 4096, MEMORY_READ), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_PROTECT, m, 0, MEMORY_READ), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_PROTECT, m, 4096, 1u << 8), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_PROTECT, m, 4096, 0x100000001ull), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_PROTECT, m, 4096, MEMORY_READ | MEMORY_EXEC), -EPERM);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_PROTECT, m, 5 * 4096, MEMORY_READ), -ENOMEM);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_PROTECT, code, 4096, RW), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_PROTECT, KERNEL_ADDRESS, 4096, MEMORY_READ), -EINVAL);
    /* MEMORY_SYNC (address, length, flags) */
    EXPECT(syscall4(SYS_MEMORY, MEMORY_SYNC, m, 4096, 1u << 9), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_SYNC, m + 1, 4096, 0), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_SYNC, m, 5 * 4096, 0), -ENOMEM);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_SYNC, m, 4096, MEMORY_SYNC_NOW), 0);  /* not a file: fine */
    /* MEMORY_ADVISE (address, length, advice) */
    EXPECT(syscall4(SYS_MEMORY, MEMORY_ADVISE, m, 4096, 99), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_ADVISE, m, 4096, (uint64_t)-1), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_ADVISE, m + 1, 4096, MEMORY_ADVICE_DONT_NEED), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_ADVISE, m, 5 * 4096, MEMORY_ADVICE_DONT_NEED), -ENOMEM);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_ADVISE, code, 4096, MEMORY_ADVICE_DONT_NEED), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_ADVISE, m, 4096, MEMORY_ADVICE_WILL_NEED), 0);
    /* Nothing refused above changed the mapping. */
    if (m > 0) {
        volatile uint8_t *bytes = (volatile uint8_t *)m;
        bytes[0] = 1;
        bytes[3 * 4096] = 2;
        EXPECT(bytes[0] + bytes[3 * 4096], 3);
        EXPECT(memory_unmap_range((void *)m, 4 * 4096), 0);
    }
    handle_close(ro);
}

/* SYS_HWINFO (abi/hwinfo.h): read-only; every argument checked, the
 * answer shortened to the caller's size, serials only for root. */
static void test_hwinfo(void)
{
    static struct hwinfo_system system;
    static struct hwinfo_smbios smbios;
    static struct hwinfo_nvme nvme;
    static char log[256];
    EXPECT(hwinfo(HWINFO_SYSTEM, &system, sizeof system, 0), (long)sizeof system);
    EXPECT(system.h.size, sizeof system);
    EXPECT(system.h.version, 5);
    EXPECT(strlen(system.build_commit) >= 7, 1);   /* version 5: the commit */
    EXPECT(strncmp(system.kernel_name, "Helium-", 7), 0);
    /* Version 3 adds the boot options; the test ISO starts "selftest". */
    EXPECT(strncmp(system.boot_options, "selftest", 8), 0);
    /* Version 4 adds the boot steps: the tests run after "Boot complete",
     * and the test kernel never shows a login screen. */
    EXPECT(system.boot_step_ms[HWINFO_BOOT_STEP_KERNEL_READY] > 0, 1);
    EXPECT(system.boot_step_ms[HWINFO_BOOT_STEP_LOGIN_SHOWN], 0);
    /* A program built for version 3 gets version 3, and nothing past it. */
    memset(&system, 0xAB, sizeof system);
    EXPECT(hwinfo(HWINFO_SYSTEM, &system, HWINFO_SYSTEM_V3_SIZE, 0), (long)HWINFO_SYSTEM_V3_SIZE);
    EXPECT(system.h.version, 3);
    EXPECT(strncmp(system.boot_options, "selftest", 8), 0);
    EXPECT(system.boot_step_ms[HWINFO_BOOT_STEP_KERNEL_READY], 0xABABABABABABABABull);
    /* A program built for version 2 gets version 2, and nothing past it. */
    memset(&system, 0xAB, sizeof system);
    EXPECT(hwinfo(HWINFO_SYSTEM, &system, HWINFO_SYSTEM_V2_SIZE, 0), (long)HWINFO_SYSTEM_V2_SIZE);
    EXPECT(system.h.version, 2);
    EXPECT((unsigned char)system.boot_options[0], 0xAB);
    EXPECT(system.secure_boot <= HWINFO_SECURE_BOOT_SETUP_MODE, 1);
    /* A program built before version 2 asks with the version 1 size: it
     * gets exactly that, called version 1, as before. */
    memset(&system, 0xAB, sizeof system);
    EXPECT(hwinfo(HWINFO_SYSTEM, &system, HWINFO_SYSTEM_V1_SIZE, 0), (long)HWINFO_SYSTEM_V1_SIZE);
    EXPECT(system.h.version, 1);
    EXPECT(system.h.size, sizeof system);
    EXPECT(system.secure_boot, 0xABABABABu);        /* past what was asked for */
    /* A smaller (older) structure gets the start, and the full size. */
    memset(&system, 0, sizeof system);
    EXPECT(hwinfo(HWINFO_SYSTEM, &system, 48, 0), 48);
    EXPECT(system.h.size, sizeof system);
    EXPECT(system.bootloader[0], 0);                /* past the 48 bytes */
    /* A bigger one: only what the kernel has. */
    EXPECT(hwinfo(HWINFO_SYSTEM, &smbios, sizeof smbios, 0), (long)sizeof system);

    /* Bad arguments, one at a time. */
    EXPECT(hwinfo(HWINFO_SYSTEM, &system, 15, 0), -EINVAL);         /* below the header */
    EXPECT(hwinfo(HWINFO_SYSTEM, &system, 0, 0), -EINVAL);
    EXPECT(hwinfo(HWINFO_OP_COUNT, &system, sizeof system, 0), -EINVAL);
    EXPECT(hwinfo(0xFFFFFFFFu, &system, sizeof system, 0), -EINVAL);
    EXPECT(hwinfo(HWINFO_SYSTEM, &system, sizeof system, 1), -EINVAL);   /* index unused */
    EXPECT(hwinfo(HWINFO_CPU, &system, sizeof system, 7), -EINVAL);
    EXPECT(syscall5(SYS_HWINFO, HWINFO_SYSTEM, (uint64_t)&system, sizeof system, 0, 1),
           -EINVAL);                                                    /* a5 unused */
    EXPECT(hwinfo(HWINFO_NVME, &nvme, sizeof nvme, 1ull << 40), -EINVAL);
    EXPECT(hwinfo(HWINFO_NVME, &nvme, sizeof nvme, 999), -ENODEV);
    EXPECT(hwinfo(HWINFO_SYSTEM, NULL, sizeof system, 0), -EFAULT);
    EXPECT(hwinfo(HWINFO_SYSTEM, (void *)KERNEL_ADDRESS, sizeof system, 0), -EFAULT);
    EXPECT(hwinfo(HWINFO_SYSTEM, (void *)NONCANONICAL, sizeof system, 0), -EFAULT);
    EXPECT(hwinfo(HWINFO_SYSTEM, (void *)UNMAPPED, sizeof system, 0), -EFAULT);
    EXPECT(hwinfo(HWINFO_SYSTEM, (void *)0x400000, sizeof system, 0), -EFAULT); /* read-only */
    EXPECT(hwinfo(HWINFO_CPU, (void *)KERNEL_ADDRESS, sizeof(struct hwinfo_cpu), 0), -EFAULT);
    EXPECT(hwinfo(HWINFO_LOG, log, 0, 0), -EINVAL);

    /* Who may: the log and serials are root's. */
    long got = hwinfo(HWINFO_LOG, log, sizeof log, 0);
    bool root = got != -EPERM;
    if (root) {
        EXPECT(got > 0 && got <= (long)sizeof log, 1);
        EXPECT(log[got - 1], 0);
        EXPECT(hwinfo(HWINFO_LOG, (void *)KERNEL_ADDRESS, 64, 0), -EFAULT);
    }
    EXPECT(hwinfo(HWINFO_SMBIOS, &smbios, sizeof smbios, 0), (long)sizeof smbios);
    EXPECT((smbios.h.flags & HWINFO_FLAG_MASKED) != 0, !root);
    if (!root)
        EXPECT(smbios.system_serial[0], 0);

    /* The firmware's temperatures and its read-only view: kept answers,
     * the same for everyone, every argument checked. */
    static struct hwinfo_thermal thermal;
    static struct hwinfo_firmware firmware;
    EXPECT(hwinfo(HWINFO_THERMAL, &thermal, sizeof thermal, 0), (long)sizeof thermal);
    EXPECT(thermal.h.size, sizeof thermal);
    EXPECT(thermal.h.version, 1);
    EXPECT(thermal.count <= HWINFO_THERMAL_MAX, 1);
    EXPECT(hwinfo(HWINFO_FIRMWARE, &firmware, sizeof firmware, 0), (long)sizeof firmware);
    EXPECT(firmware.h.size, sizeof firmware);
    EXPECT(firmware.device_count <= HWINFO_FW_DEVICES_MAX, 1);
    EXPECT(firmware.event_count <= HWINFO_FW_EVENTS_MAX, 1);
    EXPECT(hwinfo(HWINFO_FIRMWARE, &firmware, 16, 0), 16);       /* just the header */
    EXPECT(hwinfo(HWINFO_THERMAL, &thermal, 15, 0), -EINVAL);
    EXPECT(hwinfo(HWINFO_FIRMWARE, &firmware, 0, 0), -EINVAL);
    EXPECT(hwinfo(HWINFO_THERMAL, &thermal, sizeof thermal, 1), -EINVAL);
    EXPECT(hwinfo(HWINFO_FIRMWARE, &firmware, sizeof firmware, 1ull << 33), -EINVAL);
    EXPECT(syscall5(SYS_HWINFO, HWINFO_THERMAL, (uint64_t)&thermal, sizeof thermal, 0, 1),
           -EINVAL);
    EXPECT(hwinfo(HWINFO_THERMAL, NULL, sizeof thermal, 0), -EFAULT);
    EXPECT(hwinfo(HWINFO_FIRMWARE, (void *)KERNEL_ADDRESS, sizeof firmware, 0), -EFAULT);
    EXPECT(hwinfo(HWINFO_FIRMWARE, (void *)UNMAPPED, sizeof firmware, 0), -EFAULT);
    EXPECT(hwinfo(HWINFO_THERMAL, (void *)0x400000, sizeof thermal, 0), -EFAULT);
}

/* SYS_AUDIO's streams and programs (abi/audio.h): every bad argument.
 * (audiotest checks the old operations and what the streams do.) */
static void test_audio_streams(void)
{
    struct audio_stream_config good = {
        .format = AUDIO_FORMAT_S16, .channels = 2, .rate = 48000, .volume = 0,
    };
    struct audio_stream_config c;
#define BAD_CONFIG(field, value)                                        \
    do {                                                                \
        c = good;                                                       \
        c.field = value;                                                \
        EXPECT(audio_stream_open(&c), -EINVAL);                         \
    } while (0)
    BAD_CONFIG(format, 0);
    BAD_CONFIG(format, AUDIO_FORMAT_F32 + 1);
    BAD_CONFIG(channels, 0);
    BAD_CONFIG(channels, 3);
    BAD_CONFIG(rate, AUDIO_STREAM_RATE_MIN - 1);
    BAD_CONFIG(rate, AUDIO_STREAM_RATE_MAX + 1);
    BAD_CONFIG(buffer_ms, AUDIO_STREAM_BUFFER_MS_MIN - 1);
    BAD_CONFIG(buffer_ms, AUDIO_STREAM_BUFFER_MS_MAX + 1);
    BAD_CONFIG(volume, 101);
    BAD_CONFIG(flags, AUDIO_STREAM_CONFIG_FLAGS + 1);
    BAD_CONFIG(reserved[0], 1);
#undef BAD_CONFIG
    EXPECT(syscall3(SYS_AUDIO, AUDIO_STREAM_OPEN, KERNEL_ADDRESS, 0), -EFAULT);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_STREAM_OPEN, UNMAPPED, 0), -EFAULT);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_STREAM_OPEN, NONCANONICAL, 0), -EFAULT);
    EXPECT(syscall3(SYS_AUDIO, AUDIO_STREAM_OPEN, &good, 1), -EINVAL);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_STREAM_OPEN, &good, 0, 1), -EINVAL);
    EXPECT(syscall5(SYS_AUDIO, AUDIO_STREAM_OPEN, (uint64_t)&good, 0, 0, 1), -EINVAL);

    int s = audio_stream_open(&good);
    EXPECT(s >= 0, 1);
    int16_t frame[2] = { 0, 0 };
    struct audio_stream_status st;
    /* Not a stream: a bad handle, another kind of handle, a huge number. */
    int pipe_ends[2];
    EXPECT(pipe_create(pipe_ends, 0), 0);
    EXPECT(audio_stream_write(-1, frame, 4, 0), -EBADF);
    EXPECT(audio_stream_write(4096, frame, 4, 0), -EBADF);
    EXPECT(audio_stream_write(pipe_ends[1], frame, 4, 0), -EBADF);
    EXPECT(syscall5(SYS_AUDIO, AUDIO_STREAM_WRITE, (1ull << 32) | (uint64_t)s, (uint64_t)frame, 4, 0), -EBADF);
    EXPECT(audio_stream_pause(pipe_ends[0], true), -EBADF);
    EXPECT(audio_stream_flush(-1, 0), -EBADF);
    EXPECT(audio_stream_drain(-1, 0), -EBADF);
    EXPECT(audio_stream_volume(-1, 0, false), -EBADF);
    EXPECT(audio_stream_status(-1, &st), -EBADF);
    handle_close(pipe_ends[0]);
    handle_close(pipe_ends[1]);
    /* WRITE: whole frames, real memory, known flags. */
    EXPECT(audio_stream_write(s, frame, 3, 0), -EINVAL);
    EXPECT(audio_stream_write(s, frame, 4, 2), -EINVAL);
    EXPECT(audio_stream_write(s, (void *)KERNEL_ADDRESS, 4, 0), -EFAULT);
    EXPECT(audio_stream_write(s, (void *)NONCANONICAL, 4, 0), -EFAULT);
    EXPECT(audio_stream_write(s, (void *)UNMAPPED, 4, 0), -EFAULT);
    EXPECT(audio_stream_write(s, frame, UINT64_MAX & ~3ull, 0), -EFAULT);
    EXPECT(audio_stream_write(s, frame, 0, 0), 0);
    /* The other operations: arguments in range, unused ones 0. */
    EXPECT(syscall3(SYS_AUDIO, AUDIO_STREAM_PAUSE, s, 2), -EINVAL);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_STREAM_PAUSE, s, 1, 1), -EINVAL);
    EXPECT(audio_stream_flush(s, AUDIO_FADE_MAX_MS + 1), -EINVAL);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_STREAM_FLUSH, s, 0, 1), -EINVAL);
    EXPECT(audio_stream_drain(s, AUDIO_DRAIN_MAX_MS + 1), -EINVAL);
    EXPECT(syscall5(SYS_AUDIO, AUDIO_STREAM_DRAIN, s, 0, 0, 1), -EINVAL);
    EXPECT(audio_stream_volume(s, 101, false), -EINVAL);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_STREAM_VOLUME, s, 50, 2), -EINVAL);
    EXPECT(syscall5(SYS_AUDIO, AUDIO_STREAM_VOLUME, s, 50, 0, 1), -EINVAL);
    EXPECT(audio_stream_status(s, (void *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(audio_stream_status(s, (void *)UNMAPPED), -EFAULT);
    EXPECT(audio_stream_status(s, (void *)0x400000), -EFAULT);     /* our code: read-only */
    EXPECT(syscall4(SYS_AUDIO, AUDIO_STREAM_STATUS, s, &st, 1), -EINVAL);
    EXPECT(audio_stream_status(s, &st), 0);
    EXPECT(st.reserved[0] | st.reserved[6], 0);
    EXPECT(handle_close(s), 0);
    EXPECT(audio_stream_status(s, &st), -EBADF);              /* closed */

    /* The programs. */
    struct audio_program list[2];
    EXPECT(audio_programs(NULL, 0) >= 0, 1);
    EXPECT(audio_programs((void *)KERNEL_ADDRESS, 2), -EFAULT);
    EXPECT(audio_programs((void *)UNMAPPED, 2), -EFAULT);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_PROGRAMS, list, 2, 1), -EINVAL);
    EXPECT(audio_program_volume(getpid(), 101, false), -EINVAL);
    EXPECT(syscall4(SYS_AUDIO, AUDIO_PROGRAM_VOLUME, getpid(), 50, 2), -EINVAL);
    EXPECT(syscall5(SYS_AUDIO, AUDIO_PROGRAM_VOLUME, getpid(), 50, 0, 1), -EINVAL);
    EXPECT(audio_program_volume(-5, 50, false), -EINVAL);
    long r = audio_program_volume(999999999, 50, false);
    EXPECT(r == -ESRCH || r == -EPERM, 1);          /* (-EPERM: someone else logged in) */
    EXPECT(syscall3(SYS_AUDIO, AUDIO_OP_END, 0, 0), -EINVAL);
}

/* SYS_LOCK (op, handle, struct file_lock *, timeout_ms): every bad argument. */
static void test_file_locks(void)
{
    static const char path[] = "/tmp/syscalltest-lock";
    int h = file_open(path, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    int ro = file_open(path, FILE_READ);
    int dir = file_open("/tmp", FILE_READ | FILE_DIRECTORY);
    EXPECT(h >= 0 && ro >= 0 && dir >= 0, 1);
    struct file_lock l = { FILE_LOCK_SHARED, 0, 0, 0, 0 };
    EXPECT(syscall3(SYS_LOCK, 3, h, &l), -EINVAL);                     /* no such operation */
    EXPECT(syscall3(SYS_LOCK, 1ull << 32, h, &l), -EINVAL);
    EXPECT(syscall4(SYS_LOCK, FILE_LOCK_TRY, h, &l, 5), -EINVAL);      /* a timeout: waits only */
    EXPECT(syscall4(SYS_LOCK, FILE_LOCK_QUERY, h, &l, 5), -EINVAL);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, NONCANONICAL), -EFAULT);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, UNMAPPED), -EFAULT);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_QUERY, h, KERNEL_ADDRESS), -EFAULT);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, 0), -EFAULT);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, 99, &l), -EBADF);         /* no such handle */
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, -1, &l), -EBADF);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_QUERY, 0x100000000ull, &l), -EBADF);
    int shm = shm_create(4096);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, shm, &l), -EBADF);        /* not a file */
    int ends[2];
    EXPECT(pipe_create(ends, 0), 0);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, ends[0], &l), -EBADF);    /* nor is a pipe */
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, dir, &l), -EISDIR);
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_QUERY, dir, &l), -EISDIR);
    l.type = FILE_LOCK_EXCLUSIVE;
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, ro, &l), -EBADF);         /* not open for writing */
    l.type = 3;
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, &l), -EINVAL);         /* no such type */
    l.type = 0xffffffffu;
    EXPECT(syscall4(SYS_LOCK, FILE_LOCK_WAIT, h, &l, 1), -EINVAL);
    l.type = FILE_LOCK_UNLOCK;
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_QUERY, h, &l), -EINVAL);       /* ask about a lock */
    l.type = FILE_LOCK_SHARED;
    l.reserved = 2;                            /* no such flag (K237: 1 is POSIX) */
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, &l), -EINVAL);
    l.reserved = 0;
    l.start = FILE_LOCK_OFFSET_MAX + 1;
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, &l), -EINVAL);         /* past the last byte */
    l.start = 1;
    l.length = UINT64_MAX;
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, &l), -EINVAL);
    l.start = FILE_LOCK_OFFSET_MAX;
    l.length = 2;
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_QUERY, h, &l), -EINVAL);
    /* And the right ones work. */
    l.length = 1;
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_TRY, h, &l), 0);
    l = (struct file_lock){ FILE_LOCK_EXCLUSIVE, 0, 0, 0, 0 };
    EXPECT(syscall3(SYS_LOCK, FILE_LOCK_QUERY, ro, &l), 0);
    EXPECT(l.type == FILE_LOCK_SHARED && l.start == FILE_LOCK_OFFSET_MAX && l.length == 1 &&
           l.pid == getpid(), 1);
    EXPECT(file_unlock(h, 0, 0), 0);
    handle_close(ends[0]);
    handle_close(ends[1]);
    handle_close(shm);
    handle_close(dir);
    handle_close(ro);
    handle_close(h);
    file_delete(path);
}

/* SYS_LINK (abi/syscall.h, abi/file.h's LINKS): every argument of every
 * operation, in /tmp. */
static void test_links(void)
{
    static const char *const names[] = { "/tmp/sclink", "/tmp/schard", "/tmp/scloop",
                                         "/tmp/scfile" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        file_delete(names[i]);
    dir_delete("/tmp/scdir");
    int h = file_open("/tmp/scfile", FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    EXPECT(h >= 0, 1);
    if (h >= 0)
        handle_close(h);
    EXPECT(dir_create("/tmp/scdir"), 0);
    char buffer[FILE_PATH_MAX];
    static char long_text[FILE_PATH_MAX + 40];
    memset(long_text, 'l', sizeof long_text - 1);
    struct file_info info;

    /* Operations that don't exist. */
    EXPECT(syscall5(SYS_LINK, LINK_OP_COUNT, 0, 0, 0, 0), -EINVAL);
    EXPECT(syscall5(SYS_LINK, (uint64_t)-1, 0, 0, 0, 0), -EINVAL);
    EXPECT(syscall5(SYS_LINK, 1ull << 32, 0, 0, 0, 0), -EINVAL);

    /* LINK_SYMLINK (target, path). */
    EXPECT(file_symlink(NULL, "/tmp/sclink"), -EFAULT);
    EXPECT(file_symlink((const char *)KERNEL_ADDRESS, "/tmp/sclink"), -EFAULT);
    EXPECT(file_symlink((const char *)NONCANONICAL, "/tmp/sclink"), -EFAULT);
    EXPECT(file_symlink("", "/tmp/sclink"), -EINVAL);
    EXPECT(file_symlink(long_text, "/tmp/sclink"), -ENAMETOOLONG);
    EXPECT(file_symlink("scfile", NULL), -EFAULT);
    EXPECT(file_symlink("scfile", (const char *)UNMAPPED), -EFAULT);
    EXPECT(file_symlink("scfile", ""), -EINVAL);
    EXPECT(file_symlink("scfile", long_text), -ENAMETOOLONG);
    EXPECT(syscall5(SYS_LINK, LINK_SYMLINK, (uint64_t)"scfile", (uint64_t)"/tmp/sclink", 1, 0),
           -EINVAL);
    EXPECT(syscall5(SYS_LINK, LINK_SYMLINK, (uint64_t)"scfile", (uint64_t)"/tmp/sclink", 0, 1),
           -EINVAL);
    EXPECT(file_symlink("x", "/bin/sclink"), -EROFS);
    EXPECT(file_symlink("x", "/tmp/nosuchdir/sclink"), -ENOENT);
    EXPECT(file_symlink("x", "/tmp/scfile"), -EEXIST);
    EXPECT(file_symlink("x", "/tmp"), -EEXIST);
    EXPECT(file_symlink("scfile", "/tmp/sclink"), 0);
    EXPECT(file_symlink("scfile", "/tmp/sclink"), -EEXIST);

    /* LINK_READ (path, buffer, capacity). */
    EXPECT(file_readlink("/tmp/sclink", buffer, sizeof buffer), 6);
    EXPECT(strcmp(buffer, "scfile"), 0);
    EXPECT(file_readlink("/tmp/sclink", buffer, 7), 6);
    EXPECT(file_readlink("/tmp/sclink", buffer, 6), -ERANGE);
    EXPECT(file_readlink("/tmp/sclink", buffer, 0), -EINVAL);
    EXPECT(file_readlink("/tmp/sclink", NULL, 64), -EFAULT);
    EXPECT(file_readlink("/tmp/sclink", (char *)KERNEL_ADDRESS, 64), -EFAULT);
    EXPECT(file_readlink("/tmp/sclink", (char *)0x400000, 64), -EFAULT);  /* read-only */
    EXPECT(file_readlink((const char *)KERNEL_ADDRESS, buffer, 64), -EFAULT);
    EXPECT(file_readlink(long_text, buffer, 64), -ENAMETOOLONG);
    EXPECT(file_readlink("/tmp/scfile", buffer, 64), -EINVAL);           /* not a link */
    EXPECT(file_readlink("/bin/hello", buffer, 64), -EINVAL);
    EXPECT(file_readlink("/tmp/nothing", buffer, 64), -ENOENT);
    EXPECT(syscall5(SYS_LINK, LINK_READ, (uint64_t)"/tmp/sclink", (uint64_t)buffer, 64, 1),
           -EINVAL);

    /* LINK_LSTAT (path, out). */
    EXPECT(file_lstat("/tmp/sclink", &info), 0);
    EXPECT(info.type, FILE_TYPE_LINK);
    EXPECT(info.size, 6);
    EXPECT(info.mode, 0777);
    EXPECT(file_stat("/tmp/sclink", &info), 0);
    EXPECT(info.type, FILE_TYPE_FILE);
    EXPECT(file_lstat("/tmp/sclink", NULL), -EFAULT);
    EXPECT(file_lstat("/tmp/sclink", (struct file_info *)KERNEL_ADDRESS), -EFAULT);
    EXPECT(file_lstat("/tmp/sclink", (struct file_info *)0x400000), -EFAULT);
    EXPECT(file_lstat(NULL, &info), -EFAULT);
    EXPECT(file_lstat("/tmp/nothing", &info), -ENOENT);
    EXPECT(syscall5(SYS_LINK, LINK_LSTAT, (uint64_t)"/tmp/sclink", (uint64_t)&info, 1, 0),
           -EINVAL);
    EXPECT(syscall5(SYS_LINK, LINK_LSTAT, (uint64_t)"/tmp/sclink", (uint64_t)&info, 0, 1),
           -EINVAL);

    /* LINK_HARD (existing, path). */
    EXPECT(file_link(NULL, "/tmp/schard"), -EFAULT);
    EXPECT(file_link((const char *)KERNEL_ADDRESS, "/tmp/schard"), -EFAULT);
    EXPECT(file_link("/tmp/scfile", NULL), -EFAULT);
    EXPECT(file_link("/tmp/scfile", (const char *)UNMAPPED), -EFAULT);
    EXPECT(file_link("/tmp/scfile", ""), -EINVAL);
    EXPECT(file_link("/tmp/nothing", "/tmp/schard"), -ENOENT);
    EXPECT(file_link("/tmp/scdir", "/tmp/schard"), -EPERM);              /* a folder */
    EXPECT(file_link("/tmp", "/tmp/schard"), -EPERM);
    EXPECT(file_link("/bin/hello", "/tmp/schard"), -EXDEV);
    EXPECT(file_link("/tmp/scfile", "/tmp/sclink"), -EEXIST);
    EXPECT(file_link("/tmp/scfile", "/tmp/nosuchdir/schard"), -ENOENT);
    EXPECT(syscall5(SYS_LINK, LINK_HARD, (uint64_t)"/tmp/scfile", (uint64_t)"/tmp/schard", 1, 0),
           -EINVAL);
    EXPECT(syscall5(SYS_LINK, LINK_HARD, (uint64_t)"/tmp/scfile", (uint64_t)"/tmp/schard", 0, 1),
           -EINVAL);
    EXPECT(file_link("/tmp/sclink", "/tmp/schard"), 0);     /* the link's file */
    EXPECT(file_stat("/tmp/schard", &info), 0);
    EXPECT(info.type, FILE_TYPE_FILE);
    EXPECT(info.links, 2);

    /* Opening: FILE_NOFOLLOW, and a loop. */
    EXPECT(file_open("/tmp/sclink", FILE_READ | FILE_NOFOLLOW), -ELOOP);
    EXPECT(file_symlink("scloop", "/tmp/scloop"), 0);
    EXPECT(file_open("/tmp/scloop", FILE_READ), -ELOOP);
    EXPECT(file_stat("/tmp/scloop", &info), -ELOOP);
    EXPECT(file_open("/tmp/scloop", FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE), -EEXIST);

    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        EXPECT(file_delete(names[i]), 0);
    EXPECT(dir_delete("/tmp/scdir"), 0);
}

/* SYS_POWER_POLICY's bad arguments: refused before anything else is
 * looked at (the permission, the power service), so the same for anyone. */
static void test_power_policy_errors(void)
{
    EXPECT(syscall2(SYS_POWER_POLICY, 6, 0), -EINVAL);              /* no such op */
    EXPECT(syscall2(SYS_POWER_POLICY, POWER_POLICY_BACKLIGHT, 101), -EINVAL);
    EXPECT(syscall2(SYS_POWER_POLICY, 0xFFFFFFFFull, 0), -EINVAL);
    /* The processor's profile: only a profile number, never a register. */
    EXPECT(syscall2(SYS_POWER_POLICY, POWER_POLICY_CPU_PROFILE, HWINFO_PROFILE_COUNT), -EINVAL);
    EXPECT(syscall2(SYS_POWER_POLICY, POWER_POLICY_CPU_PROFILE, 0x774), -EINVAL);
    EXPECT(syscall2(SYS_POWER_POLICY, POWER_POLICY_CPU_PROFILE, 1ull << 32), -EINVAL);
    EXPECT(syscall3(SYS_POWER_POLICY, POWER_POLICY_CPU_PROFILE, 1, 1), -EINVAL);
    EXPECT(syscall2(SYS_POWER_POLICY, POWER_POLICY_SAVER_ON_BATTERY, 2), -EINVAL);
    EXPECT(syscall5(SYS_POWER_POLICY, POWER_POLICY_SAVER_ON_BATTERY, 1, 0, 0, 1), -EINVAL);
    EXPECT(syscall3(SYS_POWER_POLICY, POWER_POLICY_BUTTON_CANCEL, 0, 1), -EINVAL);
    EXPECT(syscall5(SYS_POWER_POLICY, POWER_POLICY_LID, 0, 0, 0, 1), -EINVAL);
}

/* SYS_LOG's bad arguments (the full run): none of these logs anything. */
static void test_log_errors(void)
{
    EXPECT(log_write(3, "x", 1), -EINVAL);                  /* no such level */
    EXPECT(log_write(LOG_INFO, "x", 0), -EINVAL);
    EXPECT(log_write(LOG_INFO, "\0x", 2), -EINVAL);          /* nothing before the '\0' */
    EXPECT(log_write(LOG_INFO, (const char *)KERNEL_ADDRESS, 8), -EFAULT);
    EXPECT(log_write(LOG_INFO, (const char *)UNMAPPED, 8), -EFAULT);
    EXPECT(log_write(LOG_INFO, (const char *)NONCANONICAL, 8), -EFAULT);
    EXPECT(syscall4(SYS_LOG, 99, LOG_INFO, "x", 1), -EINVAL);
    uint64_t cursor = 0;
    struct log_record record;
    EXPECT(log_read((uint64_t *)KERNEL_ADDRESS, &record, 1), -EFAULT);
    EXPECT(log_read((uint64_t *)UNMAPPED, &record, 1), -EFAULT);
    EXPECT(log_read(&cursor, &record, 0), 0);
}

/* `syscalltest log`: the kernel's program-log test (src/proc/program_log_test.c)
 * runs this and reads the kernel log after it. Every line starts with
 * "ktest-log " so the test finds them. */
static void test_log(void)
{
    test_log_errors();
    static const char plain[] = "ktest-log plain line";
    EXPECT(log_write(LOG_INFO, plain, sizeof plain - 1), (long)sizeof plain - 1);
    /* A new line, a forged tag and an escape sequence stay on one line;
     * so do DEL, a C1 control (U+0085) and a stray continuation byte. */
    static const char forged[] = "ktest-log forged\ninitk[1] uid 0: fake\x1b[2J\x7f\xc2\x85\x80!";
    EXPECT(log_write(LOG_WARNING, forged, sizeof forged - 1), (long)sizeof forged - 1);
    /* Longer than LOG_LINE_MAX: cut there. */
    static char longer[LOG_LINE_MAX + 100];
    memset(longer, 'L', sizeof longer);
    memcpy(longer, "ktest-log long ", 15);
    EXPECT(log_write(LOG_INFO, longer, sizeof longer), LOG_LINE_MAX);
    /* A '\0' ends it. */
    EXPECT(log_write(LOG_INFO, "ktest-log nul\0hidden", 20), 13);
    /* A problem: counted with the kernel's failures. */
    EXPECT(program_log(LOG_PROBLEM, "ktest-log problem %d", 42), 20);

    /* Root reads them back with who wrote them. */
    static struct log_record records[LOG_RECORDS_KEPT];
    uint64_t cursor = 0;
    long n = log_read(&cursor, records, LOG_RECORDS_KEPT);
    EXPECT(n >= 5, 1);
    bool found = false;
    for (long i = 0; i < n; i++) {
        if (strcmp(records[i].text, "ktest-log plain line") == 0 && records[i].pid == getpid()) {
            found = true;
            EXPECT(records[i].group > 0, 1);
            EXPECT(records[i].uid, 0);
            EXPECT(records[i].level, LOG_INFO);
            EXPECT(strcmp(records[i].name, "syscalltest"), 0);
        }
    }
    EXPECT(found, 1);
    EXPECT(n > 0 && cursor == records[n - 1].sequence + 1, 1);
    EXPECT(log_read(&cursor, records, LOG_RECORDS_KEPT), 0);    /* nothing new */

    /* The rate limit: 5 lines are spent, so LOG_BURST - 5 more go out at
     * once (more if a slow console lets a refill in); the rest are
     * dropped. */
    int sent = 0, dropped = 0;
    for (int i = 0; i < 40; i++) {
        long r = program_log(LOG_INFO, "ktest-log flood %d", i);
        if (r > 0)
            sent++;
        else if (r == -EAGAIN)
            dropped++;
    }
    EXPECT(sent + dropped, 40);
    EXPECT(sent >= (int)LOG_BURST - 5 && sent < 40, 1);
    /* After a refill the next line goes out, "N lines dropped" before it. */
    sleep_ms(LOG_REFILL_MS + 50);
    EXPECT(program_log(LOG_INFO, "ktest-log after the flood") > 0, 1);
    /* Over the limit again just before the end: said when it ends. */
    for (int i = 0; i < 30; i++)
        program_log(LOG_INFO, "ktest-log second flood %d", i);
}

/* `syscalltest log-user`, run as an ordinary account: tagged with its
 * uid; reading the records is root's. */
static void test_log_user(void)
{
    static const char line[] = "ktest-log user line";
    EXPECT(log_write(LOG_INFO, line, sizeof line - 1), (long)sizeof line - 1);
    uint64_t cursor = 0;
    struct log_record record;
    EXPECT(log_read(&cursor, &record, 1), -EPERM);
}

static volatile uintptr_t zero_address;     /* 0, hidden from the compiler */

/* `syscalltest hold`: see main. */
static int hold(const char *kind, const char *max_text, const char *how)
{
    int64_t max;
    if (!parse_int(max_text, &max) || max < 0 || max > 64)
        return 255;
    /* The refusal must be the system-wide cap's error (K153). */
    int expected = strcmp(kind, "shm") == 0 ? -ENOMEM :
                   strcmp(kind, "terminal") == 0 ? -EAGAIN : -ENFILE;
    int handles[64], got = 0, last = 0;
    while (got < max) {
        if (strcmp(kind, "shm") == 0)
            last = shm_create(1024 * 1024);
        else if (strcmp(kind, "terminal") == 0)
            last = terminal_open(NULL);
        else if (strcmp(kind, "audio") == 0)
            last = audio_stream_open_simple(2, 48000);
        else
            return 255;
        if (last < 0)
            break;
        handles[got++] = last;
    }
    printf("syscalltest hold: %d %s (%s%d)\n", got, kind, last < 0 ? "then " : "last ",
           last);
    if (last < 0 && last != expected)
        return 254;
    if (strcmp(how, "close") == 0) {
        for (int i = 0; i < got; i++)
            handle_close(handles[i]);
    } else if (strcmp(how, "crash") == 0) {
        return *(volatile int *)(uintptr_t)zero_address;
    } else if (strcmp(how, "wait") == 0) {
        for (;;)
            sleep_ms(1000);
    } else if (strcmp(how, "exit") != 0) {
        return 255;
    }
    return got;
}

/* --------------------------------------------- resource groups (G4) -- */

static int64_t spawn_in(int group, const char *const *argv, int argc,
                        struct process_spawned *out)
{
    struct process_spawn_env r;
    memset(&r, 0, sizeof r);
    r.spawn.program = (uint64_t)(uintptr_t)argv[0];
    r.spawn.argv = (uint64_t)(uintptr_t)argv;
    r.spawn.argc = (uint64_t)argc;
    for (int i = 0; i < 3; i++)
        r.spawn.std[i] = PIPE_SPAWN_INHERIT;
    r.spawn.uid = r.spawn.gid = PROCESS_SPAWN_SAME_ACCOUNT;
    return rgroup_spawn(&r, group, out);
}

/* SYS_PORT_SEND's attach (G4): a number above 32 bits is not cut down to
 * NO_HANDLE, and an attached handle's rights hold only known bits. */
static void test_port_attach(void)
{
    int port = port_create();
    CHECK(port >= 0);
    int ends[2];
    CHECK(pipe_create(ends, 0) == 0);
    uint32_t m = 1;
    EXPECT(syscall5(SYS_PORT_SEND, port, (uint64_t)(uintptr_t)&m, sizeof m, 0x1FFFFFFFFull, RIGHT_READ), -EBADF);
    EXPECT(syscall5(SYS_PORT_SEND, port, (uint64_t)(uintptr_t)&m, sizeof m, ends[0], RIGHT_READ | (1u << 9)),
           -EINVAL);
    EXPECT(syscall5(SYS_PORT_SEND, port, (uint64_t)(uintptr_t)&m, sizeof m, (uint64_t)(int64_t)NO_HANDLE,
                    RIGHT_READ), 0);                    /* ignored, as always */
    EXPECT(syscall5(SYS_PORT_SEND, port, (uint64_t)(uintptr_t)&m, sizeof m, ends[0], RIGHT_READ), 0);
    handle_close(ends[0]);
    handle_close(ends[1]);
    handle_close(port);
}

static void test_rgroups(void)
{
    struct process_rgroup_limits l;
    memset(&l, 0, sizeof l);
    strlcpy(l.name, "syscalltest", sizeof l.name);
    l.memory_bytes = 64ull << 20;
    l.cpu_permille = 250;
    int g = rgroup_create(&l);
    CHECK(g >= 0);
    struct process_rgroup_stats st;
    memset(&st, 0xFF, sizeof st);
    EXPECT(rgroup_stats(g, &st), 0);
    EXPECT(st.memory_limit_bytes, 64ull << 20);
    EXPECT(st.cpu_permille, 250);
    EXPECT(st.processes, 0);
    CHECK(strcmp(st.name, "syscalltest") == 0);
    EXPECT(st.disk_read_bytes, 0);              /* nobody in it yet */
    EXPECT(st.disk_written_bytes, 0);

    /* The ABI's rule: reserved 0, a cap within the machine, a name with
     * its end, given only once. */
    struct process_rgroup_limits bad = l;
    bad.reserved = 1;
    EXPECT(rgroup_create(&bad), -EINVAL);
    bad = l;
    bad.cpu_permille = 1001;
    EXPECT(rgroup_create(&bad), -EINVAL);
    bad = l;
    memset(bad.name, 'x', sizeof bad.name);
    EXPECT(rgroup_create(&bad), -EINVAL);
    EXPECT(rgroup_set_limits(g, &l), -EINVAL);          /* a name again */
    memset(l.name, 0, sizeof l.name);
    l.cpu_permille = 500;
    EXPECT(rgroup_set_limits(g, &l), 0);
    EXPECT(rgroup_stats(g, &st), 0);
    EXPECT(st.cpu_permille, 500);
    EXPECT(rgroup_stats(12345, &st), -EBADF);
    EXPECT(rgroup_create((const void *)0x10), -EFAULT);

    /* A program in it ends normally; one that spins is stopped by one
     * PROCESS_RGROUP_KILL, with whatever it started. */
    const char *hello[] = { "hello" };
    struct process_spawned sp;
    int64_t pid = spawn_in(g, hello, 1, &sp);
    CHECK(pid > 0);
    int code = -1;
    EXPECT(wait_child(pid, &code), pid);
    EXPECT(code, 0);
    handle_close(sp.handle);
    const char *spin[] = { "spin", "busy" };
    pid = spawn_in(g, spin, 2, &sp);
    CHECK(pid > 0);
    sleep_ms(50);
    EXPECT(rgroup_stats(g, &st), 0);
    EXPECT(st.processes, 1);
    EXPECT(rgroup_kill(g), 1);
    EXPECT(wait_child(pid, &code), pid);
    EXPECT(code, EXIT_KILLED);
    handle_close(sp.handle);
    EXPECT(rgroup_kill(g), 0);                           /* nobody left */
    /* K858: a program in a group can't make a group of its own to leave
     * it (syscalltest rgroupcreate exits 0 when refused) - with limits,
     * and without any yet: limits may come later, and the group is also
     * the counters and the kill boundary (the review of K858). */
    const char *escape[] = { "syscalltest", "rgroupcreate" };
    for (int limited = 1; limited >= 0; limited--) {
        struct process_rgroup_limits now;
        memset(&now, 0, sizeof now);
        now.memory_bytes = limited ? 64ull << 20 : 0;
        now.cpu_permille = limited ? 500 : 0;
        EXPECT(rgroup_set_limits(g, &now), 0);
        pid = spawn_in(g, escape, 2, &sp);
        CHECK(pid > 0);
        EXPECT(wait_child(pid, &code), pid);
        EXPECT(code, 0);
        handle_close(sp.handle);
    }
    memset(&l, 0, sizeof l);
    l.memory_bytes = 64ull << 20;
    l.cpu_permille = 500;
    EXPECT(rgroup_set_limits(g, &l), 0);
    /* Unused means 0: envp without PROCESS_SPAWN_ENVIRONMENT. */
    struct process_spawn_env r;
    memset(&r, 0, sizeof r);
    r.spawn.program = (uint64_t)(uintptr_t)"hello";
    r.spawn.argv = (uint64_t)(uintptr_t)hello;
    r.spawn.argc = 1;
    for (int i = 0; i < 3; i++)
        r.spawn.std[i] = PIPE_SPAWN_INHERIT;
    r.spawn.uid = r.spawn.gid = PROCESS_SPAWN_SAME_ACCOUNT;
    r.envc = 1;
    EXPECT(rgroup_spawn(&r, g, &sp), -EINVAL);
    EXPECT(handle_close(g), 0);
}

/* K835: a program's memory band, and the front app (only the screen's
 * owner may name it; this program owns no screen). */
static void test_memory_bands(void)
{
    EXPECT(syscall3(SYS_PROCESS, PROCESS_MEMORY_BAND, 0, MEMORY_BAND_BACKGROUND), 0);
    EXPECT(syscall3(SYS_PROCESS, PROCESS_MEMORY_BAND, 0, MEMORY_BAND_APPS), 0);
    EXPECT(syscall3(SYS_PROCESS, PROCESS_MEMORY_BAND, 0, MEMORY_BAND_SYSTEM), -EINVAL);
    EXPECT(syscall3(SYS_PROCESS, PROCESS_MEMORY_BAND, 0, MEMORY_BAND_FRONT), -EINVAL);
    EXPECT(syscall3(SYS_PROCESS, PROCESS_MEMORY_BAND, 0, 4), -EINVAL);
    EXPECT(syscall4(SYS_PROCESS, PROCESS_MEMORY_BAND, 0, MEMORY_BAND_APPS, 1), -EINVAL);
    /* Someone else's program (not ours, not our child): refused. Not
     * "pid 1": a full test run restarts accountk, which was pid 1. */
    static struct process_entry list[PROCESS_LIST_MAX];
    long count = process_list(list, PROCESS_LIST_MAX);
    int64_t other = 0;
    for (long i = 0; i < count && other == 0; i++)
        if (list[i].state == PROCESS_ENTRY_RUNNING && list[i].pid != getpid() &&
            list[i].parent_pid != getpid())
            other = list[i].pid;
    EXPECT(other != 0, 1);
    EXPECT(syscall3(SYS_PROCESS, PROCESS_MEMORY_BAND, other, MEMORY_BAND_BACKGROUND), -EPERM);
    EXPECT(syscall3(SYS_PROCESS, PROCESS_MEMORY_BAND, 999999, MEMORY_BAND_BACKGROUND), -ESRCH);
    EXPECT(syscall2(SYS_PROCESS, PROCESS_SET_FRONT, getpid()), -EPERM);
    EXPECT(syscall3(SYS_PROCESS, PROCESS_SET_FRONT, 0, 1), -EINVAL);
}

/* K851: compressed memory's stats and the strict switch. The test runs as
 * a plain user: it may read both, never set the switch. */
static void test_compressed_memory(void)
{
    static struct stats_compressed st;
    EXPECT(stats_compressed(&st), 0);
    EXPECT(st.processes <= STATS_COMPRESSED_PROCESSES, 1);
    EXPECT(st.pool_bytes <= st.cap_bytes || st.cap_bytes == 0, 1);
    EXPECT(st.strict <= 1, 1);
    EXPECT(syscall3(SYS_STATS, STATS_COMPRESSED, &st, 1), -EINVAL);
    EXPECT(syscall3(SYS_STATS, STATS_COMPRESSED, 16, 0), -EFAULT);
    int strict = memory_strict();
    EXPECT(strict == 0 || strict == 1, 1);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_POLICY, MEMORY_POLICY_STRICT_GET, 1, 0), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_POLICY, 7, 0, 0), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_POLICY, MEMORY_POLICY_STRICT_SET, 2, 0), -EINVAL);
    EXPECT(syscall4(SYS_MEMORY, MEMORY_POLICY, MEMORY_POLICY_STRICT_SET, 0, 1), -EINVAL);
    struct account_entry me;
    EXPECT(identity(&me), 0);
    if (me.uid != 0) {
        EXPECT(memory_set_strict(!strict), -EPERM);
        EXPECT(st.stored_bytes, 0);     /* root only (review K851-3) */
    }
    EXPECT(memory_strict(), strict);
}

int main(int argc, char **argv)
{
    /* `syscalltest end PID`: end that program with SYS_PROCESS_END and
     * report the result as the exit code (0, or the error number). The
     * kernel test starts this in and out of the foreground. */
    if (argc == 3 && strcmp(argv[1], "end") == 0) {
        int64_t pid;
        if (!parse_int(argv[2], &pid))
            return 255;
        int result = process_end(pid);
        return result < 0 ? -result : 0;
    }
    /* `syscalltest sched PID`: try to lower that program's priority, then
     * to suspend it (SYS_SCHED); the exit code is 0 if both worked, else
     * the first error number. Resumes it again if it was suspended. The
     * kernel's security test points this at the protected service. */
    if (argc == 3 && strcmp(argv[1], "sched") == 0) {
        int64_t pid;
        if (!parse_int(argv[2], &pid))
            return 255;
        int64_t r = syscall3(SYS_SCHED, SCHED_SET_PRIORITY, (uint64_t)pid, PRIORITY_LOW);
        if (r < 0)
            return (int)-r;
        r = syscall2(SYS_SCHED, SCHED_SUSPEND, (uint64_t)pid);
        if (r < 0)
            return (int)-r;
        syscall2(SYS_SCHED, SCHED_RESUME, (uint64_t)pid);
        return 0;
    }
    /* `syscalltest signal PID SIGNAL`: send it (SYS_SIGNAL) and report the
     * result as the exit code (0, or the error number). The kernel's
     * signal tests check who may signal whom with it. */
    if (argc == 4 && strcmp(argv[1], "signal") == 0) {
        int64_t pid, sig;
        if (!parse_int(argv[2], &pid) || !parse_int(argv[3], &sig))
            return 255;
        int result = signal_send(pid, (int)sig);
        return result < 0 ? -result : 0;
    }
    if (argc == 2 && (strcmp(argv[1], "log") == 0 || strcmp(argv[1], "log-user") == 0)) {
        if (strcmp(argv[1], "log") == 0)
            test_log();
        else
            test_log_user();
        printf("syscalltest %s: %s (%d failures)\n", argv[1], failures ? "FAILED" : "passed",
               failures);
        return failures;
    }
    /* `syscalltest hold KIND MAX HOW`: open up to MAX shared memory
     * objects of 1 MiB, terminals or audio streams (KIND shm, terminal,
     * audio), stopping at the first refusal, then HOW: "close" them and
     * exit, "exit" holding them, "crash" holding them, or "wait" until
     * ended. The exit code is how many it got (255: bad arguments). The
     * kernel's per-account limit tests (K153) run it as several accounts. */
    if (argc == 5 && strcmp(argv[1], "hold") == 0)
        return hold(argv[2], argv[3], argv[4]);
    /* `syscalltest taskman`: only the task manager's calls (the kernel's
     * task manager tests run this; the full run covers everything). */
    /* K859: run as an agent's program: it may lower its own priority but
     * not raise it again (the person lowered it, or it did). Exit 0 when
     * every refusal held. */
    if (argc == 2 && strcmp(argv[1], "agentlimits") == 0) {
        int bad = 0;
        if (sched_set_priority(0, PRIORITY_LOW) != 0) { printf("agentlimits: lowering refused\n"); bad++; }
        if (sched_get_priority(0) != PRIORITY_LOW) { printf("agentlimits: not lowered\n"); bad++; }
        int r = sched_set_priority(0, PRIORITY_NORMAL);
        if (r != -EPERM) { printf("agentlimits: raising back gave %d\n", r); bad++; }
        if (sched_set_priority(0, PRIORITY_IDLE) != 0) { printf("agentlimits: lowering again refused\n"); bad++; }
        return bad == 0 ? 0 : 1;
    }
    if (argc == 2 && strcmp(argv[1], "rgroupcreate") == 0) {
        struct process_rgroup_limits free_group;
        memset(&free_group, 0, sizeof free_group);
        strlcpy(free_group.name, "escape", sizeof free_group.name);
        int r = rgroup_create(&free_group);
        if (r >= 0)
            printf("syscalltest rgroupcreate: a group was made from inside a group\n");
        return r == -EPERM ? 0 : 1;
    }
    if (argc == 2 && strcmp(argv[1], "taskman") == 0) {
        test_task_manager();
        printf("syscalltest taskman: %s (%d failures)\n", failures ? "FAILED" : "passed",
               failures);
        return failures;
    }
    test_basic();
    test_console();
    test_processes();
    test_handles();
    test_shared_memory();
    test_handle_wait();
    test_system_info();
    test_task_manager();
    test_security();
    test_threads();
    test_clock();
    test_pipes_and_signals();
    test_memory();
    test_rgroups();
    test_memory_bands();
    test_compressed_memory();
    test_port_attach();
    test_hwinfo();
    test_audio_streams();
    test_file_locks();
    test_links();
    test_log_errors();
    test_power_policy_errors();
    printf("syscalltest: %s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures;
}
