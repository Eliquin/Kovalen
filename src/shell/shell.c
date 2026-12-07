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
#include "shell/shell.h"
#include "kernel.h"
#include "lib/panic.h"
#include "lib/kprintf.h"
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
#include "mm/pmm.h"
#include "sched/thread.h"
#include "arch/x86_64/percpu.h"
#include "sync/mutex.h"
#include "shell/jobs.h"
#include "shell/files.h"
#include "shell/boot_cmds.h"
#include "shell/input_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "shell/clip.h"
#include "shell/net_cmds.h"           /* [net] */
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "session/session.h"
#include "mm/mem_stats.h"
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

static void cmd_date(const char *args)
{
    (void)args;
    int64_t now;
    if (!time_now(&now)) {
        kprintf("The date is unknown (the real-time clock could not be read).\n");
        return;
    }
    struct date_time dt;
    time_from_unix(now, &dt);
    char text[TIME_STRING_SIZE];
    time_format(&dt, text);
    kprintf("%s\n", text);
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
 * how much it hears from its timer and from the other processors. */
static void cmd_cpus(const char *args)
{
    (void)args;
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
    kprintf("Built:    %s\n", kovalen_build_date);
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
struct command {
    const char *name;
    void (*function)(const char *args);
    const char *description;
    /* Only root may run it: it reaches past the file permissions (raw
     * disks, the kernel itself). As `user` the shell says so and points at
     * sudo, instead of failing half-way with a puzzling error. */
    bool root_only;
};
#define ROOT true                   /* the table's last column */

static const struct command commands[] = {
    { "help",     cmd_help,     "show this list", false },
    { "clear",    cmd_clear,    "clear the screen", false },
    { "echo",     cmd_echo,     "print text: 'echo hi', or into a file: 'echo hi > a.txt' (>> adds)", false },
    { "info",     cmd_info,     "show system information", false },
    { "profile",  cmd_profile,  "where the processors spend their time: 'profile 10'", ROOT },
    { "log",      cmd_log,      "the kernel's messages since boot; 'log problems': only warnings; 'log previous'", ROOT },
    { "mem",      cmd_mem,      "memory use ('mem map': the memory map, 'mem check': check the allocators)", false },
    { "uptime",   cmd_uptime,   "time since boot", false },
    { "date",     cmd_date,     "show the current date and time", false },
    { "ps",       cmd_ps,       "list the running threads and programs", false },
    { "cpus",     cmd_cpus,     "list the processors: what each runs, how busy it is", false },
    { "programs", cmd_programs, "list the programs you can run", false },
    { "run",      cmd_run,      "run a program: 'run hello', 'run spin &' (Ctrl+C stops it)", false },
    { "service",  cmd_service,  "the system services: 'service list', 'service status NAME'", false },
    { "config",   cmd_config,   "settings: 'config list', 'config show desktop', 'config help'", false },
    { "desktop",  cmd_desktop,  "start the graphical desktop (restarted if it crashes)", false },
    { "clip",     cmd_clip,     "the clipboard: 'clip' shows it, 'clip hi', 'clip < a.txt', 'clip > b.txt'", false },
    { "jobs",     cmd_jobs,     "list programs running in the background", false },
    { "whoami",   cmd_whoami,   "show which account the shell acts as", false },
    { "id",       cmd_id,       "the account's numbers: 'id', 'id root'", false },
    { "su",       cmd_su,       "act as another account: 'su' (root), 'su alice'; 'exit' goes back", false },
    { "exit",     cmd_exit,     "go back to the account you had before 'su' (or log out)", false },
    { "sudo",     cmd_sudo,     "run one command as root (asks root's password): 'sudo format sata1'", false },
    { "logout",   cmd_logout,   "log out: everything you started ends, the login screen comes back", false },
    { "passwd",   cmd_passwd,   "change your password; root: 'passwd alice' changes anyone's", false },
    { "users",    cmd_users,    "accounts: 'users', 'users create alice', 'users delete alice'", ROOT },
    { "chmod",    cmd_chmod,    "change permissions: 'chmod 644 a.txt', 'chmod u+x', 'chmod go-w'", false },
    { "chown",    cmd_chown,    "change a file's owner (root): 'chown alice:alice a.txt'", false },
    { "kill",     cmd_kill,     "stop a program by its process id or name: 'kill 3', 'kill netk'", false },
    { "sleep",    cmd_sleep,    "sleep for some seconds, e.g. 'sleep 5'", false },
    { "pwd",      cmd_pwd,      "show the current directory", false },
    { "cd",       cmd_cd,       "change directory: 'cd /disk', 'cd ..'", false },
    { "ls",       cmd_ls,       "list a directory: 'ls', 'ls /disk'", false },
    { "cat",      cmd_cat,      "show a file: 'cat notes.txt'", false },
    { "touch",    cmd_touch,    "create an empty file", false },
    { "cp",       cmd_cp,       "copy a file: 'cp a.txt b.txt', 'cp a.txt /tmp'", false },
    { "mv",       cmd_mv,       "move or rename: 'mv a.txt docs/'", false },
    { "rm",       cmd_rm,       "delete files: 'rm a.txt'; 'rm -r dir' deletes a directory tree", false },
    { "mkdir",    cmd_mkdir,    "make a directory", false },
    { "rmdir",    cmd_rmdir,    "remove an empty directory", false },
    { "df",       cmd_df,       "show mounted volumes and free space", false },
    { "sync",     cmd_sync,     "write all cached data to the disks now", false },
    { "disks",    cmd_disks,    "list disks and partitions", false },
    { "lspci",    cmd_lspci,    "list PCI devices", false },
    { "ifconfig", cmd_ifconfig, "network adapters: link, MAC, IPv4 address, counters", false },
    { "net",      cmd_ifconfig, "the same as ifconfig", false },
    { "ping",     cmd_ping,     "is a machine there? 'ping 10.0.2.2', 'ping example.org 10'", false },
    { "nslookup", cmd_nslookup, "a name's address (DNS): 'nslookup example.org'", false },
    { "host",     cmd_nslookup, "the same as nslookup", false },
    { "nc",       cmd_nc,       "talk TCP: 'nc example.org 80', 'nc -l 9000'", false },
    { "netcat",   cmd_nc,       "the same as nc", false },
    { "fetch",    cmd_fetch,    "download over plain HTTP (no TLS): 'fetch http://10.0.2.2:8000/a'", false },
    { "wget",     cmd_fetch,    "the same as fetch", false },
    { "netstat",  cmd_netstat,  "every socket: connections and servers ('netstat -l', '-v')", false },
    { "httpd",    cmd_httpd,    "serve a folder over HTTP: 'httpd 8080 /home/root'", false },
    { "wifi",     cmd_wifi,     "Wi-Fi: 'wifi scan', 'wifi connect NAME', 'wifi log save FILE'", false },
    { "mount",    cmd_mount,    "mount a FAT32 volume: 'mount sata1p1 [/data]'", ROOT },
    { "umount",   cmd_umount,   "unmount a volume: 'umount /disk'", ROOT },
    { "format",   cmd_format,   "erase a disk and make it FAT32: 'format sata1 [LABEL]'", ROOT },
    { "fsck",     cmd_fsck,     "check a FAT32 volume: 'fsck [/disk] [repair]'", ROOT },
    { "bootcheck", cmd_bootcheck, "the boot files' hashes: as the boot judged them, and again now", ROOT },
    { "keymap",   cmd_keymap,   "keyboard layout: 'keymap' lists them, 'keymap de' switches", false },
    { "input",    cmd_input,    "show the keyboard and mouse: devices, pointer, locks", false },
    { "crash",    cmd_crash,    "crash on purpose: divide|pagefault|stack|overflow|mutex|assert", ROOT },
    { "reboot",   cmd_reboot,   "save everything and restart the computer", false },
    { "shutdown", cmd_shutdown, "save everything and switch the computer off", false },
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

static void cmd_help(const char *args)
{
    (void)args;
    kprintf("Commands:\n");
    for (unsigned i = 0; i < COMMAND_COUNT; i++)
        kprintf("  %s - %s%s\n", commands[i].name, commands[i].description,
                commands[i].root_only ? " [root]" : "");
    kprintf("[root]: only root may; as 'user' type 'sudo <command>'.\n");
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

    /* Split "echo hello world" into name "echo" and args "hello world". */
    char *args = line;
    while (*args && *args != ' ')
        args++;
    if (*args == ' ') {
        *args = '\0';               /* end the name here... */
        args++;                     /* ...and the args start after it */
    }

    for (unsigned i = 0; i < COMMAND_COUNT; i++) {
        if (strcmp(line, commands[i].name) == 0) {
            if (commands[i].root_only && !shell_is_root()) {
                kprintf("%s: only root may do this. Try 'sudo %s%s%s'.\n", line, line,
                        *args ? " " : "", args);
                return;
            }
            commands[i].function(args);
            return;
        }
    }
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

/* "alice@kovalen>" - '>' for an ordinary account, '#' for root: the
 * Unix sign that care is needed. Also the line editor's prompt callback
 * (Ctrl+L, a list of completions). */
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
    kprintf("%s@kovalen%s ", name, root ? "#" : ">");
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
