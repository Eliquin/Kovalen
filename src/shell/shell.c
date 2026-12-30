/*
 * shell.c - a tiny command line, so we can actually USE our kernel.
 *
 * It reads a line from the keyboard, then compares it with the known
 * commands. This is the fun file to experiment in: try adding your own
 * command (see "HOW TO ADD A COMMAND" below).
 */
#include "sched/profile.h"
#include "fs/logkeep.h"
#include <stdint.h>
#include <stdarg.h>
#include "shell/shell.h"
#include "kernel.h"
#include "lib/panic.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "lib/klog.h"
#include "arch/x86_64/cpu_info.h"
#include "boot/boot_info.h"
#include "boot/build_info.h"
#include "drivers/screen.h"
#include "lib/string.h"
#include "drivers/timer.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "drivers/rtc.h"
#include "lib/time.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "shell/power.h"
#include "mm/pmm.h"
#include "sched/thread.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/tlb_stats.h"
#include "sync/mutex.h"
#include "shell/jobs.h"
#include "security/apps.h"
#include "shell/recover_cmds.h"
#include "shell/image_cmds.h"
#include "shell/diag_cmds.h"
#include "shell/memtest_cmds.h"
#include "shell/files.h"
#include "shell/disk_cmds.h"
#include "shell/boot_cmds.h"
#include "shell/input_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "shell/homes_cmds.h"
#include "shell/time_cmds.h"
#include "shell/hw_cmds.h"
#include "shell/acpi_cmds.h"
#include "shell/battery_cmds.h"
#include "shell/power_cmds.h"
#include "shell/sensors_cmds.h"
#include "shell/complete.h"
#include "shell/clip.h"
#include "shell/net_cmds.h"           /* [net] */
#include "shell/random_cmds.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "session/session.h"
#include "mm/mem_stats.h"
#include "sync/sync_stats.h"
#include "proc/terminal.h"


/* ---------------------------------------------------------------- commands */

static void cmd_help(const char *args);

static void cmd_clear(const char *args)
{
    (void)args;
    kprintf("\f");             /* form feed: the console clears the screen */
}

static void cmd_uptime(const char *args)
{
    (void)args;
    uint64_t ms = timer_uptime_ms();
    uint64_t seconds = ms / 1000;
    kprintf("Up for %luh %02lum %02lus (%lu timer ticks)\n",
            seconds / 3600, seconds / 60 % 60, seconds % 60, timer_ticks());
}

/* List every thread: what it's doing, how much CPU time it used, and how
 * much of its stack it has needed so far. */
static void cmd_ps(const char *args)
{
    (void)args;
    enum { MAX_SHOWN = 64 };
    struct thread_info *list = kmalloc(MAX_SHOWN * sizeof *list);
    if (list == NULL) {
        kprintf("ps: out of memory\n");
        return;
    }
    size_t count = thread_snapshot(list, MAX_SHOWN);

    struct sched_stats stats;
    sched_get_stats(&stats);

    kprintf("  ID  %-20s %-8s %3s %10s  %s\n", "NAME", "STATE", "ON", "CPU (ms)", "STACK USED");
    for (size_t i = 0; i < count; i++) {
        const struct thread_info *t = &list[i];
        char on[8] = "-";               /* which processor runs it now */
        if (t->cpu >= 0)
            ksnprintf(on, sizeof on, "%d", t->cpu);
        kprintf("%4lu  %-20s %-8s %3s %10lu  %lu of %lu KiB\n", t->id, t->name,
                thread_state_name(t->state), on, t->cpu_ms,
                (t->stack_used + 1023) / 1024, t->stack_size / 1024);
    }
    if (stats.threads > count)
        kprintf("  ... and %lu more\n", stats.threads - count);

    uint64_t busy = stats.total_ms > stats.idle_ms ? stats.total_ms - stats.idle_ms : 0;
    uint64_t percent = stats.total_ms ? busy * 100 / stats.total_ms : 0;
    kprintf("%lu threads, %lu context switches, %u processor(s) busy %lu%% of the time\n",
            stats.threads, stats.context_switches, stats.cpus, percent);
    kfree(list);

    /* And the user programs. */
    struct process_info *procs = kmalloc(MAX_SHOWN * sizeof *procs);
    if (procs == NULL)
        return;
    count = process_snapshot(procs, MAX_SHOWN);
    int64_t init_pid = 0;
    struct process *init = process_init_get();
    if (init != NULL) {
        init_pid = process_pid(init);
        process_put(init);
    }
    if (count > 0) {
        kprintf("\n PID  PARENT  %-6s %-16s %-8s %10s  %s\n", "USER", "PROGRAM", "STATE",
                "MEMORY", "HANDLES");
        for (size_t i = 0; i < count; i++) {
            const struct process_info *p = &procs[i];
            char parent[16];
            if (p->parent_pid == 0)
                strlcpy(parent, p->pid == init_pid ? "kernel" : "shell", sizeof parent);
            else
                ksnprintf(parent, sizeof parent, "%ld", p->parent_pid);
            char user[16];
            kprintf("%4ld  %6s  %-6s %-16s %-8s %7lu KiB  %d\n", p->pid, parent,
                    account_user_name(p->uid, user, sizeof user), p->name,
                    p->state == PROCESS_ALIVE ? "running" : "finished",
                    p->memory_pages * 4, p->handles);
        }
    }
    kfree(procs);
}

/* `cpus`: each processor - what it runs now, how busy it has been, and
 * how much it hears from its timer and from the other processors.
 * `cpus tlb`: where the TLB shootdowns come from (PLAN.md K254).
 * `cpus locks`: how often the locks were contended (sync/sync_stats.h). */
static void cmd_cpus(const char *args)
{
    if (strcmp(args, "tlb") == 0) {
        tlb_stats_print(kprintf);
        return;
    }
    if (strcmp(args, "locks") == 0) {
        sync_stats_print(kprintf, NULL);
        return;
    }
    if (*args != '\0') {
        kprintf("Usage: cpus [tlb | locks]\n");
        return;
    }
    struct cpu_sched_info *list = kmalloc(MAX_CPUS * sizeof *list);
    if (list == NULL) {
        kprintf("cpus: out of memory\n");
        return;
    }
    size_t count = sched_cpu_snapshot(list, MAX_CPUS);
    kprintf(" CPU  APIC  %-20s %5s %12s %10s %10s\n", "RUNNING", "BUSY", "TIMER TICKS",
            "IPIS", "TLB FLUSH");
    for (size_t i = 0; i < count; i++) {
        const struct cpu_sched_info *c = &list[i];
        kprintf("%4u  %4u  %-20s %4lu%% %12lu %10lu %10lu\n", c->index, c->apic_id,
                c->running, c->busy_percent, c->timer_ticks, c->ipis, c->shootdowns);
    }
    if (count <= 1)
        kprintf("One processor schedules threads (clock: %s).\n", timer_description());
    else
        kprintf("%zu processors share one run queue; device interrupts go to processor 0.\n",
                count);
    kfree(list);
}

/*
 * `mem`: how the memory is used - RAM, the kernel heap (with its peak and
 * its objects by size), kernel address space, and each program's share.
 * `mem map`: the physical memory map the bootloader gave us.
 */
static void cmd_mem(const char *args)
{
    if (strcmp(args, "map") == 0) {
        print_memory_map();
        return;
    }
    if (strcmp(args, "check") == 0) {
        /* Walk the allocators' own data: every bitmap, free list, poison
         * byte and counter. Read-only; finds damage before it spreads. */
        char problem[192];
        bool pages_ok = pmm_check_consistency(problem, sizeof problem);
        kprintf("Page allocator: %s%s\n", pages_ok ? "consistent" : "PROBLEM: ",
                pages_ok ? "" : problem);
        bool heap_ok = kheap_check_consistency(problem, sizeof problem);
        kprintf("Kernel heap:    %s%s\n", heap_ok ? "consistent" : "PROBLEM: ",
                heap_ok ? "" : problem);
        return;
    }
    if (*args != '\0') {
        kprintf("Usage: mem [map | check]\n");
        return;
    }
    mem_stats_print(kprintf, "", true);

    enum { PROCESSES_SHOWN = 64 };
    struct process_info *procs = kmalloc(PROCESSES_SHOWN * sizeof *procs);
    if (procs == NULL)
        return;
    size_t count = process_snapshot(procs, PROCESSES_SHOWN);
    uint64_t total_pages = 0;
    for (size_t i = 0; i < count; i++)
        total_pages += procs[i].memory_pages;
    kprintf("Programs:      %lu running, %lu KiB of their own memory", count, total_pages * 4);
    for (size_t i = 0; i < count; i++)
        kprintf("%s %s %lu KiB", i == 0 ? ":" : ",", procs[i].name, procs[i].memory_pages * 4);
    kprintf("\n('mem map' shows the physical memory map, 'mem check' checks the allocators; "
            "'ps' the programs in detail.)\n");
    kfree(procs);
}

static void cmd_info(const char *args)
{
    (void)args;
    const struct cpu_info *cpu = cpu_info();
    char features[256];
    cpu_info_feature_names(features, sizeof features);
    const char *hypervisor = cpu_hypervisor_name();

    kprintf("Kovalen %s - a small x86_64 learning kernel\n", KOVALEN_VERSION);
    kprintf("Built:    %s%s%s\n", kovalen_build_date, kovalen_build_commit[0] ? ", commit " : "",
            kovalen_build_commit);
    kprintf("CPU:      %s\n", cpu->brand[0] ? cpu->brand : cpu->vendor);
    kprintf("          %s, family %u, model %u, stepping %u\n", cpu->vendor,
            cpu->family, cpu->model, cpu->stepping);
    kprintf("Features: %s\n", features);
    kprintf("Machine:  %s\n", hypervisor != NULL ? hypervisor : "real hardware");
    kprintf("Firmware: %s, started by %s %s\n", boot_firmware_name(boot_info()->firmware),
            boot_info()->bootloader_name, boot_info()->bootloader_version);
    kprintf("Screen:   %lu x %lu pixels\n", screen_width(), screen_height());
    kprintf("Uptime:   %lu s\n", timer_uptime_ms() / 1000);
    kprintf("Kernel code is at %p\n", (void *)&cmd_info);
}

/* The kernel's messages since it started: `log`, or `log problems`;
 * `log previous`: the boot before's, kept on the system disk (the last
 * thing it wrote is how far it got - fs/logkeep.h). */
static void cmd_log(const char *args)
{
    if (strcmp(args, "problems") == 0) {
        klog_print_history(true);
    } else if (*args == '\0') {
        klog_print_history(false);
    } else if (strcmp(args, "previous") == 0) {
        char path[FILE_PATH_MAX];
        if (!logkeep_previous_path(path, sizeof path)) {
            kprintf("log: no system disk, so no log of the boot before\n");
            return;
        }
        kprintf("%s:\n", path);
        cmd_cat(path);
    } else {
        kprintf("Usage: log [problems | previous]\n");
    }
}

/* Where the processors spend their time: `profile [seconds]` samples
 * for that long (default 5) and shows the top kernel functions and
 * programs (sched/profile.h). */
static void cmd_profile(const char *args)
{
    uint64_t seconds = 0;
    for (const char *p = args; *p; p++) {
        if (*p < '0' || *p > '9' || seconds > PROFILE_SECONDS_MAX) {
            seconds = 0;
            break;
        }
        seconds = seconds * 10 + (uint64_t)(*p - '0');
    }
    if (*args == '\0')
        seconds = 5;
    if (seconds == 0 || seconds > PROFILE_SECONDS_MAX) {
        kprintf("Usage: profile [seconds]  (1 to %u; 5 if not said)\n", PROFILE_SECONDS_MAX);
        return;
    }
    struct profile_result *r = kmalloc(sizeof *r);
    if (r == NULL) {
        kprintf("profile: out of memory\n");
        return;
    }
    kprintf("Sampling for %lu second(s)...\n", (unsigned long)seconds);
    int err = profile_run(seconds * 1000, r);
    if (err < 0)
        kprintf("profile: %s\n", err == -EBUSY ? "another profile is running" : error_name(err));
    else
        profile_print(r);
    kfree(r);
}

/* Sleep for some seconds (default 3). The shell thread sleeps; the CPU
 * is free for other threads (or idles) meanwhile. */
static void cmd_sleep(const char *args)
{
    uint64_t seconds = 0;
    for (const char *p = args; *p; p++) {
        if (*p < '0' || *p > '9' || seconds > 86400) {
            kprintf("Usage: sleep [seconds]  (a whole number, at most 86400)\n");
            return;
        }
        seconds = seconds * 10 + (uint64_t)(*p - '0');
    }
    if (*args == '\0')
        seconds = 3;
    kprintf("Sleeping for %lu second(s)...\n", seconds);
    thread_sleep_ms(seconds * 1000);
    kprintf("Awake!\n");
}

/*
 * Deliberately crash, to see the crash reporting in action. Each kind
 * exercises a different part of the error handling:
 *   divide    - a simple CPU exception (divide by zero)
 *   pagefault - reading memory that isn't mapped
 *   stack     - a destroyed stack pointer: the CPU can't even report the
 *               fault, which becomes a DOUBLE FAULT. Without the emergency
 *               stack from the TSS (gdt.c) this would reset the computer.
 *   overflow  - endless recursion: the stack grows down into its GUARD
 *               PAGE (see vmm_alloc), and the report names the cause.
 *   mutex     - locking a mutex twice: a deadlock, detected and reported
 *               instead of freezing the system forever
 *   assert    - a failed KASSERT: a kernel bug detected by our own checks
 */
/*
 * Calls itself forever, using 256 bytes of stack per call. The noinline
 * attribute and the asm stop the compiler from turning the recursion into
 * a loop (which would use no stack at all). The compiler also refuses
 * recursion that obviously never ends, so there is an exit it can't rule
 * out: a volatile variable that nothing ever sets.
 */
static volatile bool stop_recursing;

__attribute__((noinline)) static uint64_t recurse_forever(uint64_t depth)
{
    if (stop_recursing)
        return depth;
    volatile uint8_t buffer[256];
    buffer[0] = (uint8_t)depth;
    __asm__ volatile ("" : : "r"(buffer) : "memory");
    return recurse_forever(depth + 1) + buffer[0];
}

/* Write `count` bytes into a 16-byte array: more than 16 run over the
 * stack canary, and the check on return stops the kernel. */
__attribute__((noinline))
static void overflow_an_array(size_t count)
{
    char buffer[16];
    char *p = buffer;
    __asm__ volatile ("" : "+r"(p));    /* hide the size from the compiler */
    for (size_t i = 0; i < count; i++)
        p[i] = 'A';
    __asm__ volatile ("" : : "r"(buffer) : "memory");
}

static void cmd_crash(const char *args)
{
    if (strcmp(args, "divide") == 0) {
        kprintf("Dividing by zero on purpose...\n");
        /* Assembly, because dividing by zero in C is "undefined behaviour":
         * the compiler might remove it or do something odd. */
        __asm__ volatile ("xor %%ecx, %%ecx\n"
                          "div %%ecx" : : : "eax", "ecx", "edx");
    } else if (strcmp(args, "pagefault") == 0) {
        kprintf("Reading from unmapped address 0x10 on purpose...\n");
        /* The empty asm hides the value from the compiler, which would
         * otherwise (rightly) refuse to compile an obviously bad pointer. */
        uintptr_t address = 0x10;
        __asm__ volatile ("" : "+r"(address));
        volatile uint64_t *bad = (volatile uint64_t *)address;
        (void)*bad;
    } else if (strcmp(args, "stack") == 0) {
        kprintf("Destroying the stack pointer on purpose...\n");
        /* Point rsp at unmapped memory, then use the stack. */
        __asm__ volatile ("xor %%esp, %%esp\n"
                          "push %%rax" : : : "memory");
    } else if (strcmp(args, "overflow") == 0) {
        kprintf("Recursing forever on purpose, until the stack overflows...\n");
        recurse_forever(0);
    } else if (strcmp(args, "smash") == 0) {
        kprintf("Writing past the end of an array on the stack on purpose...\n");
        overflow_an_array(64);
    } else if (strcmp(args, "mutex") == 0) {
        kprintf("Locking the same mutex twice on purpose...\n");
        static struct mutex demo = MUTEX_INIT(demo, "crash demo");
        mutex_lock(&demo);
        mutex_lock(&demo);
    } else if (strcmp(args, "assert") == 0) {
        kprintf("Failing an assertion on purpose...\n");
        int two = 2;
        __asm__ volatile ("" : "+r"(two));   /* hide the value from the optimiser */
        KASSERT(two + two == 5);
    } else {
        kprintf("Usage: crash divide | pagefault | stack | overflow | smash | mutex | assert\n"
                "Each stops the kernel with an error report.\n");
    }
}

/*
 * HOW TO ADD A COMMAND
 *   1. write a function like the ones above:  static void cmd_xyz(const char *args)
 *   2. add a line for it in this table
 * `args` is the text typed after the command name (or "" if none).
 */
/* The categories `help` shows, in this order (the table is sorted by
 * them). `key` is what 'help KEY' takes. */
enum command_category {
    CAT_CONSOLE, CAT_FILES, CAT_PROGRAMS, CAT_ACCOUNTS, CAT_SYSTEM, CAT_DISKS,
    CAT_NETWORK, CAT_DEVICES, CAT_POWER, CAT_DEBUG, CAT_COUNT
};

static const struct {
    const char *key;
    const char *title;
} categories[CAT_COUNT] = {
    [CAT_CONSOLE]  = { "console",  "Console" },
    [CAT_FILES]    = { "files",    "Files and folders" },
    [CAT_PROGRAMS] = { "programs", "Programs" },
    [CAT_ACCOUNTS] = { "accounts", "Accounts and sign-in" },
    [CAT_SYSTEM]   = { "system",   "System" },
    [CAT_DISKS]    = { "disks",    "Disks and volumes" },
    [CAT_NETWORK]  = { "network",  "Network" },
    [CAT_DEVICES]  = { "devices",  "Devices" },
    [CAT_POWER]    = { "power",    "Power" },
    [CAT_DEBUG]    = { "debug",    "Debugging" },
};

struct command {
    const char *name;
    void (*function)(const char *args);
    uint8_t category;               /* enum command_category */
    /* ROOT: only root may run it - it reaches past the file permissions
     * (raw disks, the kernel itself). As `user` the shell says so and
     * points at sudo, instead of failing half-way with a puzzling error;
     * `help` and Tab don't show it to anyone else. (The kernel or the
     * service behind it refuses others too: the shell's check is for a
     * clear message, not the protection.)
     * ALIAS: another name for the command before it with the same
     * function; `help` shows it on that command's line.
     * SERVICES: it needs the services (initk, process 1), which never
     * run in the rescue console: there `help` and Tab leave it out, and
     * `help NAME` says so (typed, it still runs, and says why it can't). */
    uint8_t flags;
    const char *description;
    /* What only root may do with it, shown to root only (NULL: nothing). */
    const char *root_part;
};
#define ROOT     1u
#define ALIAS    2u
#define SERVICES 4u

static const struct command commands[] = {
    /* CAT_CONSOLE */
    { "help",     cmd_help,     CAT_CONSOLE,  0,
      "show this list", NULL },
    { "clear",    cmd_clear,    CAT_CONSOLE,  0,
      "clear the screen", NULL },
    { "echo",     cmd_echo,     CAT_CONSOLE,  0,
      "print text: 'echo hi', or into a file: 'echo hi > a.txt' (>> adds)", NULL },
    { "sleep",    cmd_sleep,    CAT_CONSOLE,  0,
      "sleep for some seconds, e.g. 'sleep 5'", NULL },
    { "clip",     cmd_clip,     CAT_CONSOLE,  0,
      "the clipboard: 'clip' shows it, 'clip hi', 'clip < a.txt', 'clip > b.txt'", NULL },
    /* CAT_FILES */
    { "pwd",      cmd_pwd,      CAT_FILES,    0,
      "show the current directory", NULL },
    { "cd",       cmd_cd,       CAT_FILES,    0,
      "change directory: 'cd /disk', 'cd ..'", NULL },
    { "ls",       cmd_ls,       CAT_FILES,    0,
      "list a directory: 'ls', 'ls /disk'", NULL },
    { "cat",      cmd_cat,      CAT_FILES,    0,
      "show a file: 'cat notes.txt'", NULL },
    { "touch",    cmd_touch,    CAT_FILES,    0,
      "create an empty file", NULL },
    { "cp",       cmd_cp,       CAT_FILES,    0,
      "copy a file: 'cp a.txt b.txt', 'cp a.txt /tmp'", NULL },
    { "mv",       cmd_mv,       CAT_FILES,    0,
      "move or rename: 'mv a.txt docs/'", NULL },
    { "ln",       cmd_ln,       CAT_FILES,    0,
      "a second name for a file: 'ln a.txt b.txt'; 'ln -s TARGET NAME' a symbolic link",
      NULL },
    { "readlink", cmd_readlink, CAT_FILES,    0,
      "what a symbolic link points to: 'readlink NAME'", NULL },
    { "rm",       cmd_rm,       CAT_FILES,    0,
      "delete files: 'rm a.txt'; 'rm -r dir' deletes a directory tree", NULL },
    { "mkdir",    cmd_mkdir,    CAT_FILES,    0,
      "make a directory", NULL },
    { "rmdir",    cmd_rmdir,    CAT_FILES,    0,
      "remove an empty directory", NULL },
    { "chmod",    cmd_chmod,    CAT_FILES,    0,
      "change permissions: 'chmod 644 a.txt', 'chmod u+x', 'chmod go-w'", NULL },
    { "chown",    cmd_chown,    CAT_FILES,    ROOT,
      "change a file's owner: 'chown alice:alice a.txt'", NULL },
    /* CAT_PROGRAMS */
    { "search",   cmd_search,   CAT_FILES,    0,
      "find files by name: 'search report 2026', 'search --in /disk1 *.jpg|*.png'", NULL },
    { "du",       cmd_du,       CAT_FILES,    0,
      "how big each folder is: 'du', 'du /disk1/Photos'", NULL },
    { "kondensar", cmd_kondensar, CAT_FILES,  0,
      "zip, tar, tar.gz and gz archives: 'kondensar list a.zip', 'kondensar help'", NULL },
    { "programs", cmd_programs, CAT_PROGRAMS, 0,
      "list the programs you can run", NULL },
    { "run",      cmd_run,      CAT_PROGRAMS, 0,
      "run a program: 'run hello', 'run spin &' (Ctrl+C stops it)", NULL },
    { "install",  cmd_install,  CAT_PROGRAMS, ROOT,
      "install an app (or update it): 'install /disk/hello-window.kapp'", NULL },
    { "uninstall", cmd_uninstall, CAT_PROGRAMS, ROOT,
      "remove an installed app, keeping its data: 'uninstall hello-window'", NULL },
    { "apps",     cmd_apps,     CAT_PROGRAMS, 0,
      "the installed apps ('run NAME' starts one); 'apps check NAME': what changed", NULL },
    { "jobs",     cmd_jobs,     CAT_PROGRAMS, 0,
      "list programs running in the background", NULL },
    { "ps",       cmd_ps,       CAT_PROGRAMS, 0,
      "list the running threads and programs", NULL },
    { "kill",     cmd_kill,     CAT_PROGRAMS, 0,
      "stop a program politely: 'kill 3', 'kill notepad'; 'kill -9 3' at once", NULL },
    { "nice",     cmd_nice,     CAT_PROGRAMS, 0,
      "a program's priority: 'nice 3', 'nice 3 low' (idle, low, normal)", "; and 'high'" },
    { "suspend",  cmd_suspend,  CAT_PROGRAMS, 0,
      "pause a program: it gets no processor time ('resume' lets it run)", NULL },
    { "resume",   cmd_resume,   CAT_PROGRAMS, 0,
      "let a suspended program run again", NULL },
    { "startup",  cmd_startup,  CAT_PROGRAMS, 0,
      "your startup apps: 'startup', 'startup add notepad', 'startup disable ID'", NULL },
    /* CAT_ACCOUNTS */
    { "whoami",   cmd_whoami,   CAT_ACCOUNTS, 0,
      "show which account the shell acts as", NULL },
    { "id",       cmd_id,       CAT_ACCOUNTS, 0,
      "the account's numbers: 'id', 'id root'", NULL },
    { "su",       cmd_su,       CAT_ACCOUNTS, 0,
      "act as another account: 'su' (root), 'su alice'; 'exit' goes back", NULL },
    { "exit",     cmd_exit,     CAT_ACCOUNTS, 0,
      "go back to the account you had before 'su' (or log out)", NULL },
    { "sudo",     cmd_sudo,     CAT_ACCOUNTS, 0,
      "run one command as root (asks root's password): 'sudo COMMAND'", NULL },
    { "passwd",   cmd_passwd,   CAT_ACCOUNTS, 0,
      "change your password", "; 'passwd alice' changes anyone's" },
    { "lock",     cmd_lock,     CAT_ACCOUNTS, 0,
      "lock the screen: your password unlocks it", NULL },
    { "logout",   cmd_logout,   CAT_ACCOUNTS, 0,
      "log out: everything you started ends, the login screen comes back", NULL },
    { "users",    cmd_users,    CAT_ACCOUNTS, ROOT,
      "accounts: 'users', 'users create alice', 'users delete alice'", NULL },
    { "homes",    cmd_homes,    CAT_ACCOUNTS, ROOT,
      "where the homes are kept; 'homes setup sata1p2' encrypts them there", NULL },
    /* CAT_SYSTEM */
    { "info",     cmd_info,     CAT_SYSTEM,   0,
      "show system information", NULL },
    { "uptime",   cmd_uptime,   CAT_SYSTEM,   0,
      "time since boot", NULL },
    { "date",     cmd_date,     CAT_SYSTEM,   0,
      "the date, the time and the time zone", "; 'date set 2026-12-08 14:30' sets the clock" },
    { "timezone", cmd_timezone, CAT_SYSTEM,   0,
      "the time zone the clock is in", "; 'timezone set +01:00 Berlin' chooses one" },
    { "cpus",     cmd_cpus,     CAT_SYSTEM,   0,
      "list the processors: what each runs, how busy it is",
      "; 'cpus tlb': where TLB shootdowns come from; 'cpus locks': lock contention" },
    { "mem",      cmd_mem,      CAT_SYSTEM,   0,
      "memory use ('mem map': the memory map, 'mem check': check the allocators)", NULL },
    { "service",  cmd_service,  CAT_SYSTEM,   SERVICES,
      "the system services: 'service list', 'service status NAME'",
      "; 'service start|stop|restart NAME', 'service log NAME [previous]'" },
    { "config",   cmd_config,   CAT_SYSTEM,   0,
      "settings: 'config list', 'config show desktop', 'config help'", NULL },
    { "desktop",  cmd_desktop,  CAT_SYSTEM,   0,
      "start the graphical desktop (restarted if it crashes)", NULL },
    { "log",      cmd_log,      CAT_SYSTEM,   ROOT,
      "the kernel's messages since boot; 'log problems': only warnings; 'log previous'", NULL },
    { "crashes",  cmd_crashes,  CAT_SYSTEM,   ROOT,
      "what crashed - programs, services, the kernel: 'crashes', 'crashes previous'", NULL },
    { "memtest",  cmd_memtest,  CAT_SYSTEM,   ROOT,
      "test the free RAM for bad bits: 'memtest', 'memtest 512 3' (MB, passes)", NULL },
    { "selftest", cmd_selftest, CAT_SYSTEM,   ROOT,
      "each app checks itself: 'selftest' (all), 'selftest notepad paint'", NULL },
    { "profile",  cmd_profile,  CAT_SYSTEM,   ROOT,
      "where the processors spend their time: 'profile 10'", NULL },
    { "security", cmd_security, CAT_SYSTEM,   0,
      "what may run, and the service: 'security', 'security check PATH'",
      "; 'security allow|disallow PATH', 'security log'" },
    { "agents",   cmd_agents,   CAT_SYSTEM,   0,
      "see, limit, pause and stop agents: 'agents', 'agents grant NAME read PATH'",
      "; 'agents make|start|pause|resume|stop|remove|records NAME', 'agents report'" },
    { "boot",     cmd_boot,     CAT_SYSTEM,   0,
      "Secure Boot, the boot check and policy, the boot options and steps' times", NULL },
    { "bootcheck",cmd_bootcheck,CAT_SYSTEM,   0,
      "the boot files' hashes: as the boot judged them, and again now", NULL },
    { "random",   cmd_random,   CAT_SYSTEM,   0,
      "the random generator: ready or not, its sources and their health", NULL },
    /* CAT_DISKS */
    { "disks",    cmd_disks,    CAT_DISKS,    0,
      "list disks and partitions", NULL },
    { "df",       cmd_df,       CAT_DISKS,    0,
      "show mounted volumes and free space", NULL },
    { "sync",     cmd_sync,     CAT_DISKS,    0,
      "write all cached data to the disks now", NULL },
    { "mount",    cmd_mount,    CAT_DISKS,    0,
      "mount a volume: 'mount usb1p1'; root also the computer's disks, 'mount sata1p1 /data'", NULL },
    { "umount",   cmd_umount,   CAT_DISKS,    0,
      "unmount a volume: 'umount /disk1' (a USB drive: the same as eject)", NULL },
    { "eject",    cmd_eject,    CAT_DISKS,    0,
      "make a USB drive safe to remove: 'eject /disk1', 'eject usb1p1'", NULL },
    { "recover",  cmd_recover,  CAT_DISKS,    ROOT,
      "copy files or a whole folder onto another disk, checked; again continues: "
      "'recover /windows/Users/Ana/Pictures /rescued'; '--partial' when not all can be listed",
      NULL },
    { "image",    cmd_image,    CAT_DISKS,    ROOT,
      "copy a whole (dying) disk into a file, with a map of bad sectors: "
      "'image usb0 /disk1/usb0.img'; 'image --resume ...' continues (checks it is the same "
      "disk; '--resume --force-source' when it can't tell)", NULL },
    { "fsck",     cmd_fsck,     CAT_DISKS,    ROOT,
      "check a FAT32, exFAT or ext4 volume: 'fsck [/disk|usb0p1] [repair]'", NULL },
    { "format",   cmd_format,   CAT_DISKS,    ROOT,
      "erase a disk and make it FAT32 (or ext4): 'format [--ext4] sata1 [LABEL]'", NULL },
    { "disk",     cmd_disk,     CAT_DISKS,    ROOT,
      "partitions: 'disk show usb0', 'disk create usb0 2G', 'disk delete usb0p2', 'disk help'",
      NULL },
    /* CAT_NETWORK */
    { "ifconfig", cmd_ifconfig, CAT_NETWORK,  0,
      "network adapters: link, MAC, IPv4 address, counters; 'net status', 'net log' "
      "(every program's connections), 'net off' / 'net on' (root)", NULL },
    { "net",      cmd_ifconfig, CAT_NETWORK,  ALIAS,
      "the same as ifconfig", NULL },
    { "ping",     cmd_ping,     CAT_NETWORK,  0,
      "is a machine there? 'ping 10.0.2.2', 'ping example.org 10'", NULL },
    { "nslookup", cmd_nslookup, CAT_NETWORK,  0,
      "a name's address (DNS): 'nslookup example.org'", NULL },
    { "host",     cmd_nslookup, CAT_NETWORK,  ALIAS,
      "the same as nslookup", NULL },
    { "nc",       cmd_nc,       CAT_NETWORK,  0,
      "talk TCP: 'nc example.org 80', 'nc -l 9000'", NULL },
    { "netcat",   cmd_nc,       CAT_NETWORK,  ALIAS,
      "the same as nc", NULL },
    { "fetch",    cmd_fetch,    CAT_NETWORK,  0,
      "download over HTTP or HTTPS: 'fetch https://example.org/a'", NULL },
    { "wget",     cmd_fetch,    CAT_NETWORK,  ALIAS,
      "the same as fetch", NULL },
    { "netstat",  cmd_netstat,  CAT_NETWORK,  0,
      "every socket: connections and servers ('netstat -l', '-v')", NULL },
    { "httpd",    cmd_httpd,    CAT_NETWORK,  0,
      "serve a folder over HTTP: 'httpd 8080 /home/root'", NULL },
    { "wifi",     cmd_wifi,     CAT_NETWORK,  0,
      "Wi-Fi: 'wifi scan', 'wifi connect NAME', 'wifi log save FILE'", NULL },
    { "firewall", cmd_firewall, CAT_NETWORK,  0,
      "the firewall's rules and what it dropped: 'firewall', 'firewall drops'",
      "; 'firewall allow tcp 80', 'firewall block both with ADDRESS', "
      "'firewall explain tcp ADDRESS:PORT', 'firewall network home', 'firewall on|off'" },
    /* CAT_DEVICES */
    { "hw",       cmd_hw,       CAT_DEVICES,  0,
      "the hardware: 'hw' (the computer), 'hw drivers', 'hw usb', 'hw disks' (health), "
      "'hw thermal', 'hw power', 'hw firmware', 'hw all'",
      NULL },
    { "volume",   cmd_volume,   CAT_DEVICES,  0,
      "sound: 'volume 70', 'volume mute'; per program: 'volume apps', 'volume app music 40'",
      NULL },
    { "lspci",    cmd_lspci,    CAT_DEVICES,  0,
      "list PCI devices", NULL },
    { "acpi",     cmd_acpi,     CAT_DEVICES,  ROOT,
      "the firmware's AML: 'acpi', 'acpi devices', 'acpi tree \\_SB', 'acpi eval PATH._BST', 'acpi events'; '> FILE' saves it",
      NULL },
    { "input",    cmd_input,    CAT_DEVICES,  0,
      "show the keyboard and mouse: devices, pointer, locks", NULL },
    { "keymap",   cmd_keymap,   CAT_DEVICES,  0,
      "keyboard layout: 'keymap' lists them, 'keymap de' switches", NULL },
    /* CAT_POWER */
    { "battery",  cmd_battery,  CAT_POWER,    0,
      "the battery, the charger and the lid: charge, time left, wear, cycles", NULL },
    { "power",    cmd_power,    CAT_POWER,    0,
      "the processor's power: profile, Speed Shift, idle states, clocks; "
      "'power saver|balanced|performance', 'power battery-saver on|off', "
      "'power report [seconds] [file]'", NULL },
    { "sensors",  cmd_sensors,  CAT_POWER,    0,
      "every temperature: the firmware's sensors (ACPI), the processor's; the fans", NULL },
    { "reboot",   cmd_reboot,   CAT_POWER,    0,
      "save everything and restart the computer", NULL },
    { "shutdown", cmd_shutdown, CAT_POWER,    0,
      "save everything and switch the computer off", NULL },
    /* CAT_DEBUG */
    { "crash",    cmd_crash,    CAT_DEBUG,    ROOT,
      "crash on purpose: divide|pagefault|stack|overflow|mutex|assert", NULL },
};

#define COMMAND_COUNT (sizeof(commands) / sizeof(commands[0]))

/* For Tab completion (complete.h). */
size_t shell_command_count(void)
{
    return COMMAND_COUNT;
}

const char *shell_command_name(size_t index)
{
    return index < COMMAND_COUNT ? commands[index].name : "";
}

static int rescue_override = -1;

void shell_test_rescue(int rescue)
{
    rescue_override = rescue;
}

static bool in_rescue(void)
{
    return rescue_override >= 0 ? rescue_override != 0 : session_rescue_active();
}

/* May this account use it at all? (Root-only commands: root.) */
static bool command_allowed(size_t index, bool root)
{
    return index < COMMAND_COUNT && (root || !(commands[index].flags & ROOT));
}

bool shell_command_shown(size_t index, bool root)
{
    return command_allowed(index, root) &&
           !((commands[index].flags & SERVICES) && in_rescue());
}

/* ---------------------------------------------------------------- help */

struct help_out {
    char  *text;
    size_t size, length;
};

__attribute__((format(printf, 2, 3)))
static void help_add(struct help_out *o, const char *format, ...)
{
    if (o->length + 1 >= o->size)
        return;
    va_list ap;
    va_start(ap, format);
    size_t n = kvsnprintf(o->text + o->length, o->size - o->length, format, ap);
    va_end(ap);
    o->length = o->length + n < o->size ? o->length + n : o->size - 1;    /* cut off */
}

/* One command's line, with its other names ("ifconfig ... (also: net)"). */
static void help_command(struct help_out *o, size_t i, bool root)
{
    const struct command *c = &commands[i];
    help_add(o, "  %-10s %s", c->name, c->description);
    if (root && c->root_part != NULL)
        help_add(o, "%s [root]", c->root_part);
    for (size_t j = i + 1; j < COMMAND_COUNT && (commands[j].flags & ALIAS); j++)
        help_add(o, "%s%s", j == i + 1 ? " (also: " : ", ", commands[j].name);
    if (i + 1 < COMMAND_COUNT && (commands[i + 1].flags & ALIAS))
        help_add(o, ")");
    help_add(o, "%s", root && (c->flags & ROOT) ? " [root]" : "");
    help_add(o, "%s\n", (c->flags & SERVICES) && in_rescue()
                         ? " (not in the rescue console: no service runs here)" : "");
}

/* One category: its header, then its commands; nothing if none is shown. */
static bool help_category(struct help_out *o, unsigned category, bool root, bool blank_before)
{
    bool any = false;
    for (size_t i = 0; i < COMMAND_COUNT; i++) {
        const struct command *c = &commands[i];
        if (c->category != category || (c->flags & ALIAS) || !shell_command_shown(i, root))
            continue;
        if (!any)
            help_add(o, "%s%s\n", blank_before ? "\n" : "", categories[category].title);
        any = true;
        help_command(o, i, root);
    }
    return any;
}

/* `help recovery`: the ways through a recovery, with the commands as they
 * are typed - only commands that work in the rescue console (no service
 * runs there). */
static const char recovery_guide[] =
    "Recovery: getting files off a computer that doesn't start. As root, in the\n"
    "rescue console - the boot menu's \"Kovalen (rescue console, writing to USB\n"
    "disks)\": no services, USB sticks writable, the NVMe SSD never written.\n"
    "\n"
    "1. Find the disks\n"
    "  disks                  every disk and partition, and where it is mounted\n"
    "  hw disks               the disks' own health; FAILING: copy what matters first\n"
    "  df                     what is mounted, and the free space\n"
    "2. Mount\n"
    "  mount nvme0p2 /windows a volume, at a folder you choose (NTFS: read-only)\n"
    "  mount usb0 /rescued    the stick to copy onto\n"
    "3. Look\n"
    "  ls /windows/Users      ('cd', 'cat', 'cp' work as usual)\n"
    "  search --in /windows *.jpg|*.png    files by name\n"
    "  du /windows/Users      how big each folder is\n"
    "4. Copy: recover or image?\n"
    "  recover /windows/Users/Ana /rescued\n"
    "      copies every file it can read, checks each copy, lists what it\n"
    "      skipped in /rescued/recover-report.txt; the same command continues.\n"
    "      'recover --partial ...' when part of the folder can't be listed.\n"
    "  image nvme0p2 /rescued/nvme0p2.img\n"
    "      keeps a whole disk or partition, unreadable sectors too (zeros, listed\n"
    "      in nvme0p2.img.map): for a dying disk, before anything else reads it\n"
    "      hard. 'image --resume nvme0p2 /rescued/nvme0p2.img' continues.\n"
    "  Copy onto ANOTHER disk with room (an image is as big as the whole disk or\n"
    "  partition), never onto the disk being rescued: both refuse that.\n"
    "5. Check a volume\n"
    "  fsck /rescued          only looks: changes nothing\n"
    "  fsck /rescued repair   repairs it (writes!); never the NVMe SSD. Image a\n"
    "                         dying disk before repairing anything on it.\n"
    "6. Why did it fail?\n"
    "  log problems           this boot's warnings ('log previous': the last boot)\n"
    "  crashes previous       what crashed in the last boot\n"
    "  boot, bootcheck        the boot's steps and options; the boot files' hashes\n"
    "7. Finish\n"
    "  sync                   everything onto the disks now\n"
    "  eject usb0             the stick is safe to remove\n"
    "  reboot                 (or 'shutdown')\n"
    "Never 'format' or 'disk delete' anything on a disk you are rescuing: they erase.\n";

int shell_help_text(char *text, size_t size, bool root, const char *topic)
{
    struct help_out o = { text, size, 0 };
    if (size > 0)
        text[0] = '\0';
    while (topic != NULL && *topic == ' ')
        topic++;
    if (topic != NULL && *topic != '\0') {
        if (strcmp(topic, "recovery") == 0) {
            help_add(&o, "%s", recovery_guide);
            return 0;
        }
        for (unsigned k = 0; k < CAT_COUNT; k++)
            if (strcmp(topic, categories[k].key) == 0)
                return help_category(&o, k, root, false) ? 0 : -ENOENT;
        for (size_t i = 0; i < COMMAND_COUNT; i++) {
            if (strcmp(topic, commands[i].name) != 0 || !command_allowed(i, root))
                continue;
            size_t main = i;                    /* an alias: its command's line */
            while (main > 0 && (commands[main].flags & ALIAS))
                main--;
            help_command(&o, main, root);
            return 0;
        }
        return -ENOENT;
    }
    help_add(&o, "Commands by category. 'help CATEGORY' shows one category, "
                 "'help COMMAND' one command;\nprograms and installed apps start by their "
                 "name, or 'run NAME' ('programs' lists them).\n");
    for (unsigned k = 0; k < CAT_COUNT; k++)
        help_category(&o, k, root, true);
    help_add(&o, "\nCategories:");
    for (unsigned k = 0; k < CAT_COUNT; k++) {
        bool any = false;
        for (size_t i = 0; i < COMMAND_COUNT && !any; i++)
            any = commands[i].category == k && shell_command_shown(i, root);
        if (any)
            help_add(&o, " %s", categories[k].key);
    }
    help_add(&o, "\n'help recovery': getting files off a disk that won't start, step by step.\n");
    if (in_rescue())
        help_add(&o, "The rescue console: no service runs, so the commands that need them "
                     "('service') are\nnot listed.\n");
    if (root)
        help_add(&o, "[root]: only root may; another account types 'sudo COMMAND'.\n");
    else
        help_add(&o, "Commands that need root are not listed; root sees them, or "
                     "'sudo COMMAND' with root's password.\n");
    /* The last line, the one still on the screen when the list is long. */
    help_add(&o, "Longer than the screen? Shift+Page Up / Shift+Page Down scroll back "
                 "and forth.\n");
    return 0;
}

static void cmd_help(const char *args)
{
    enum { HELP_TEXT_MAX = 16384 };
    char *text = kmalloc(HELP_TEXT_MAX);
    if (text == NULL) {
        kprintf("help: out of memory\n");
        return;
    }
    if (shell_help_text(text, HELP_TEXT_MAX, shell_is_root(), args) < 0)
        kprintf("help: no command or category '%s'. Type 'help' for the list.\n", args);
    else
        kprintf("%s", text);
    kfree(text);
}

/* ----------------------------------------------------------------- the shell */

/* Find and run the command typed in `line` (shell.h). */
void shell_execute(char *line)
{
    /* Skip leading spaces. */
    while (*line == ' ')
        line++;
    if (*line == '\0')
        return;                     /* empty line: do nothing */

    /* A shutdown or restart is on its way (shell/power.h): nothing new
     * starts - a mount, a disk change or a program now would be cut off
     * by the disks being switched off (audit 13). */
    if (power_shutting_down()) {
        struct power_state state;
        power_state_get(&state);
        kprintf("The computer is %s (now: %s): no commands are taken any more.\n",
                state.action == POWER_RESTART ? "restarting" : "shutting down",
                power_phase_name(state.phase));
        return;
    }

    /* Split "echo hello world" into name "echo" and args "hello world". */
    char *args = line;
    while (*args && *args != ' ')
        args++;
    if (*args == ' ') {
        *args = '\0';               /* end the name here... */
        args++;                     /* ...and the args start after it */
    }

    /* The shell's own commands come first: they are the system's, as
     * /bin is. An installed app of the same name can't be installed now
     * (apps_begin refuses the names), but one installed before may
     * exist: say how to reach it. */
    for (unsigned i = 0; i < COMMAND_COUNT; i++) {
        if (strcmp(line, commands[i].name) == 0) {
            char app[FILE_PATH_MAX];
            if (apps_program_path(line, app))
                kprintf("(this is the shell's '%s'; the installed app '%s' has the same "
                        "name: start it with 'run %s')\n", line, line, app);
            if ((commands[i].flags & ROOT) && !shell_is_root()) {
                kprintf("%s: only root may do this. Try 'sudo %s%s%s'.\n", line, line,
                        *args ? " " : "", args);
                return;
            }
            commands[i].function(args);
            return;
        }
    }
    /* Any other name: a program's, as `run NAME` would find it - /bin,
     * then an installed app - with the very same checks (K655). */
    if (jobs_run_typed(line, args))
        return;
    kprintf("Unknown command '%s'. Type 'help' for a list.\n", line);
}

/*
 * A terminal window learns where the shell is from two escape codes the
 * console doesn't need (xterm's "operating system commands"):
 *     ESC ] 7 ; file://kovalen/disk/docs BEL    the working directory
 *     ESC ] 0 ; /disk/docs BEL                  the title (tab, window)
 * The Terminal names its tab after it, opens new tabs and Files there.
 * In the path, '%', ' ' and control bytes are written %XX (as in a URL);
 * the title just gets '?' for control bytes (they would end the code).
 */
static void tell_terminal_where(const char *cwd)
{
    char url[FILE_PATH_MAX * 3 + 1];
    char title[FILE_PATH_MAX];
    size_t n = 0, t = 0;
    for (const char *p = cwd; *p && n + 4 < sizeof url; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= ' ' || c == '%' || c == 0x7F) {
            static const char hex[] = "0123456789ABCDEF";
            url[n++] = '%';
            url[n++] = hex[c >> 4];
            url[n++] = hex[c & 15];
        } else {
            url[n++] = (char)c;
        }
        if (t + 1 < sizeof title)
            title[t++] = c < ' ' || c == 0x7F ? '?' : (char)c;
    }
    url[n] = '\0';
    title[t] = '\0';
    kprintf("\x1b]7;file://kovalen%s\x07\x1b]0;%s\x07", url, title);
}

/* "alice@kovalen:/disk3>" - the account, the working directory (so `cd`
 * needs no message of its own), and '>' for an ordinary account, '#' for
 * root: the Unix sign that care is needed. Also the line editor's prompt
 * callback (Ctrl+L, a list of completions). */
void shell_prompt(void)
{
    struct shell_session *session = shell_session();
    if (session->terminal != NULL)
        tell_terminal_where(session->cwd);
    struct cred me = cred_current();
    char name[ACCOUNT_NAME_MAX];
    account_user_name(me.uid, name, sizeof name);
    bool root = cred_is_root(&me);
    shell_color(root ? SHELL_RED : SHELL_GREEN);
    kprintf("%s@kovalen:%s%s ", name, session->cwd, root ? "#" : ">");
    shell_color(SHELL_WHITE);
}

/* Prompt, line, command - until the session ends (never, on the console). */
static void shell_loop(struct shell_session *session)
{
    char line[SHELL_LINE_MAX];
    while (!session->ended) {
        jobs_reap();
        shell_prompt();
        shell_read_command(line, sizeof line);
        shell_color(SHELL_GRAY);
        if (!session->ended)
            shell_execute(line);
        if (session->terminal == NULL && session_logout_requested())
            session->ended = true;
    }
}

void shell_run_session(void)
{
    struct shell_session *session = shell_session();
    session->ended = false;
    shell_loop(session);
    session->ended = false;
}

void shell_console_reset(const char *cwd)
{
    struct shell_session *session = shell_console_session();
    jobs_release_all();
    while (session->su_depth > 0)
        session->su_depth--;            /* (the caller sets the account) */
    memset(session->su_stack, 0, sizeof session->su_stack);
    line_history_clear(&session->history);
    strlcpy(session->cwd, cwd, sizeof session->cwd);
    session->ended = false;
}

/*
 * A terminal window's shell (proc/terminal.c starts a kernel thread here,
 * running as the window's user). Its own session: working directory,
 * history, `su`s and jobs. It ends with `exit`, or when the window
 * closes; then its jobs are stopped and the window is told.
 */
void shell_terminal_main(struct terminal *t, const char *cwd)
{
    struct thread *self = thread_current();
    struct shell_session *session = kzalloc(sizeof *session);
    if (session == NULL) {
        terminal_shell_ended(t);
        terminal_put(t);
        return;
    }
    session->terminal = t;
    strlcpy(session->cwd, cwd, sizeof session->cwd);
    self->terminal = t;                 /* from here on kprintf goes there */
    self->shell_session = session;

    kprintf("Kovalen shell. Type 'help' to see what you can do, 'exit' to close.\n\n");
    if (shell_is_root())
        shell_recovery_key_reminder();
    shell_loop(session);

    jobs_release_all();
    /* Leave the account as it was, for whatever runs on this thread. */
    while (session->su_depth > 0)
        cred_set_current(session->su_stack[--session->su_depth]);
    self->terminal = NULL;
    self->shell_session = NULL;
    terminal_shell_ended(t);
    terminal_put(t);
    kfree(session);
}
