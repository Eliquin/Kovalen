/*
 * process.h - user processes: running programs, isolated from each other.
 *
 * WHAT IS A PROCESS?
 * A running program, with everything it owns:
 *   - its own ADDRESS SPACE: the lower half of virtual memory is private.
 *     Address 0x400000 means different RAM in every process, so one
 *     program can't even SEE another's memory, let alone damage it.
 *   - its THREADS: one to start with, more if it asks (SYS_THREAD). They
 *     share everything above and below; each has its own registers,
 *     stack and thread-local storage
 *   - its HANDLES: the kernel objects it may use (shared memory, ports)
 *   - its MEMORY REGIONS: the program image, its stack, memory it asked for
 *
 * The program runs in ring 3 ("user mode"). It can't execute privileged
 * instructions, can't touch kernel memory, can't talk to hardware. Its only
 * way to get anything done is to ask the kernel with a system call.
 *
 * CRASH RESILIENCE - the point of all this
 * If a program does something illegal (reads a bad address, executes
 * garbage, divides by zero), the CPU raises an exception. In the kernel
 * that would mean panic. But when the exception came from ring 3, the
 * kernel simply ends THAT process, frees everything it owned, and carries
 * on. The kernel and every other program keep running.
 *
 * USER MEMORY LAYOUT (lower half, 128 TiB)
 *   0x0000000000000000  never mapped: NULL pointers always crash
 *   0x0000000000400000  the program (code, constants, data), from its ELF file
 *   0x0000100000000000  memory the program asks for (SYS_MEMORY_MAP) and
 *                       shared memory it maps, each behind a guard gap
 *   0x00007fffffff0000  the top of the stack (grows down; 256 KiB, or what
 *                       the program file asks for, up to 64 MiB), with
 *                       unmapped space below it, so an overflow crashes
 *                       cleanly instead of running into other data
 *
 * LIFETIME
 * A process is reference-counted: each of its threads holds a reference
 * until that thread is gone, and its creator holds one (the "handle") until it has
 * collected the exit code (process_wait + process_release, or SYS_WAIT) or
 * no longer cares. A finished process whose exit code hasn't been
 * collected yet is a "zombie": it owns no memory any more, only its exit
 * code.
 *
 * ENDING A PROGRAM WITH SEVERAL THREADS (the "exit group")
 * Whatever ends a program - exit() in any thread, a crash in any thread,
 * a kill - the first thread to reach process_exit() becomes the EXITER:
 * it marks the process `exiting`, interrupts every other thread (each
 * leaves the process the next time it would return to the program, or
 * at once if it is waiting interruptibly), and waits until it is the last
 * one. Only then does it close the handles and free the memory: no other
 * thread can be using them any more.
 */
#ifndef PROC_PROCESS_H
#define PROC_PROCESS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lib/list.h"
#include "sched/wait.h"
#include "sched/thread.h"        /* THREAD_NAME_MAX */
#include "sync/mutex.h"
#include "proc/object.h"
#include "abi/syscall.h"
#include "abi/file.h"
#include "abi/stats.h"
#include "abi/process.h"
#include "proc/cred.h"
#include "proc/signal_state.h"
#include "proc/program_log.h"
#include "proc/environment.h"
#include "proc/region_tree.h"
#include "mm/vmm.h"               /* struct vmm_table_account */

struct interrupt_frame;
struct thread;
struct shm;
struct port_charge;

#define USER_IMAGE_START   0x0000000000010000ull  /* lowest address for a program */
#define USER_MAP_START     0x0000100000000000ull  /* SYS_MEMORY_MAP area          */
#define USER_MAP_END       0x0000700000000000ull
#define USER_STACK_TOP     0x00007fffffff0000ull
#define USER_STACK_PAGES   64                      /* 256 KiB                     */
/*
 * THE MAIN STACK'S SIZE (PLAN.md K232). USER_STACK_PAGES is the default,
 * and the least a program gets. A program that needs more says so in its
 * file: the PT_GNU_STACK program header's size, which the GNU linker sets
 * with `-z stack-size=N` (proc/elf.c reads it). Up to USER_STACK_MAX_PAGES;
 * a file asking for more is refused (-ENOEXEC, and a line in the log).
 * The whole stack is promised when the program starts (mm/user_memory.h),
 * so it counts in PROCESS_MEMORY_LIMIT_PAGES and in what the machine can
 * promise; its pages get RAM only as they are touched. Below its lowest
 * page nothing is ever mapped, so an overflow still faults.
 * The program is told the size in the auxiliary vector (AT_KOVALEN_STACK,
 * abi/program.h): musl's getrlimit(RLIMIT_STACK) reports it.
 */
#define USER_STACK_MAX_PAGES 16384                 /* 64 MiB                      */

/* Address space layout randomisation: each program's stack top is moved
 * down, and its mapped memory (heap, shared memory) up, by a random
 * number of pages, so an attacker can't know where they are. */
#define ASLR_STACK_PAGES   (1ull << 22)            /* stack: up to 16 GiB lower   */
#define ASLR_MAP_PAGES     (1ull << 28)            /* map area: up to 1 TiB higher */

/*
 * At most this much private memory per process: half the machine's RAM,
 * never less than PROCESS_MEMORY_LIMIT_PAGES (256 MiB) nor more than
 * PROCESS_MEMORY_LIMIT_MAX_PAGES (8 GiB). A fixed 256 MiB was too little
 * for real programs: FFmpeg's HEVC decoder with one frame thread per
 * processor on a 12-thread laptop needs more for a 1080p 10-bit film, and
 * its picture allocations failed ("Could not find ref", PLAN.md K347).
 * What all programs together may promise is still capped by the machine
 * (mm/user_memory.h): one big program can't take the kernel's reserve.
 */
#define PROCESS_MEMORY_LIMIT_PAGES     65536        /* the least: 256 MiB      */
#define PROCESS_MEMORY_LIMIT_MAX_PAGES (1u << 21)   /* the most: 8 GiB         */
size_t process_memory_limit_pages(void);
/* ...and programs can never take the last 2 MiB of RAM: the kernel needs
 * some to keep running (and to clean up the greedy program). */
#define USER_MEMORY_RESERVE_PAGES  512
/*
 * Limits on MAPPINGS, whatever they map. Private memory is limited above;
 * but mapping the same shared object again and again costs no new frames,
 * only kernel memory - a vm_region and page tables per mapping - so a
 * loop of SYS_SHM_MAP could otherwise eat the kernel's RAM. These caps
 * bound what any one process can make the kernel spend on its behalf.
 */
/* Eight times the private limit (at least 2 GiB): room for a 1 GiB file
 * mapped whole beside everything else a program maps (the Foundation's
 * stress test); page tables only for the pages touched. */
#define PROCESS_MAPPED_LIMIT_PAGES (8 * process_memory_limit_pages())
/* musl's malloc maps each large block on its own: a decoder holding
 * dozens of pictures and per-thread buffers needs more than 1024. A
 * region is under 256 bytes of kernel memory (one slab slot, its tree
 * links included): 8192 of them at most 2 MiB. Looking one up costs
 * O(log n) (proc/region_tree.h, K373). */
#define PROCESS_MAX_REGIONS        8192
/*
 * Process-count limits. Every process - running, or a zombie whose exit
 * code nobody collected yet - holds kernel memory (descriptor, kernel
 * stack, page tables). Without a cap, a program spawning in a loop (a
 * "fork bomb", or just a bug) would exhaust it. Spawning beyond a limit
 * fails with -EAGAIN ("try again later": once children are collected).
 */
/*
 * The total is bounded by PROCESS_LIST_MAX (abi/syscall.h: a task
 * manager's buffer of that many entries always holds the whole list).
 * One parent may own all but PROCESS_SPARE of them, so a program that
 * starts children in a loop (a build, a test runner, a launcher) is not
 * stopped at an arbitrary small number, yet the desktop can still start a
 * task manager to end it. Each process costs well under 64 KiB of kernel
 * memory when idle (descriptor, kernel stack, page tables), so the total
 * stays below 16 MiB.
 */
#define PROCESS_MAX_TOTAL          PROCESS_LIST_MAX                 /* 256 */
#define PROCESS_SPARE              16
#define PROCESS_MAX_CHILDREN       (PROCESS_MAX_TOTAL - PROCESS_SPARE) /* per parent, zombies included */
/*
 * Thread limits (SYS_THREAD). Each thread costs a kernel stack (16 KiB +
 * a guard page), its FPU save area and a descriptor - about 20 KiB - so
 * the system-wide cap keeps program threads below ~40 MiB of kernel
 * memory, and the per-program cap leaves room for everyone else. A
 * program's first thread counts too.
 */
#define PROCESS_MAX_THREADS        256
#define THREADS_MAX_TOTAL          2048
/*
 * Per account (K861). One person's account - its programs and its
 * agents' (they run as it) - may hold at most half the processes and half
 * the threads, so one account can't starve another; and the people's
 * accounts together never take the last PROCESS_RESERVE processes and
 * THREADS_RESERVE threads, which stay for root and the system accounts
 * (the services initk starts again, the login screen as nobody). Root
 * and the system accounts (uids below ACCOUNT_SVC_PEOPLE_FIRST, and
 * nobody) have no limit of their own. -EAGAIN past a limit, as at the
 * system's.
 */
#define ACCOUNT_PROCESS_MAX        (PROCESS_MAX_TOTAL / 2)          /* 128 */
#define ACCOUNT_THREADS_MAX        (THREADS_MAX_TOTAL / 2)          /* 1024 */
#define PROCESS_RESERVE            32
#define THREADS_RESERVE            256
/* Within its person's share, one agent's programs (K889 review): at most
 * a quarter of the account's, so a looping agent leaves its person room
 * for the desktop, the session and their restarts. */
#define AGENT_PROCESS_MAX          (ACCOUNT_PROCESS_MAX / 4)        /* 32 */
#define AGENT_THREADS_MAX          (ACCOUNT_THREADS_MAX / 4)        /* 256 */

enum process_state {
    PROCESS_ALIVE,
    PROCESS_ZOMBIE,         /* finished; exit code not yet collected */
};

enum region_kind {
    REGION_IMAGE,           /* part of the program file   */
    REGION_STACK,
    REGION_ANONYMOUS,       /* SYS_MEMORY_MAP, SYS_MEMORY anonymous private */
    REGION_SHARED,          /* a mapped shared memory object */
    REGION_FILE,            /* a mapped file, through its page cache */
};

/*
 * One contiguous piece of a process's memory, with one protection
 * (proc/process_memory.c). Pages get RAM on first touch; a region only
 * says what that RAM is to be (zeroes, a shared memory object's pages, a
 * file's cached pages, or a private copy of them).
 */
struct vm_region {
    struct list_node   node;        /* in process->regions, sorted by start */
    struct region_tree_node tree;   /* in process->region_tree (K373)   */
    uintptr_t          start;
    size_t             pages;
    uint32_t           prot;        /* MEMORY_READ/WRITE (abi/memory.h)     */
    uint32_t           max_prot;    /* what prot may become (the handle's
                                       and the file's rights)              */
    enum region_kind   kind;
    bool               shared;      /* REGION_FILE: a shared mapping        */
    bool               image;       /* REGION_FILE: part of the program's
                                       own image (K90) - fixed, like
                                       REGION_IMAGE                        */
    bool               charged;     /* its pages are committed
                                       (mm/user_memory.h)                  */
    bool               on_touch;    /* REGION_ANONYMOUS, MEMORY_ON_TOUCH:
                                       not charged; each page is committed
                                       when it gets RAM and uncommitted
                                       when it gives it back (K586)        */
    uint64_t           mapping_id;  /* the same for every piece of one
                                       mapping (SYS_MEMORY_UNMAP removes
                                       all of them)                        */
    uintptr_t          mapping_start, mapping_end;
                                    /* the whole mapping's range when it
                                       was made: every piece lies in it,
                                       so the unmap of all of them looks
                                       only there                          */
    uint64_t           offset;      /* in pages: into the shm or the file   */
    struct shm        *shm;         /* REGION_SHARED: a reference           */
    struct page_cache *cache;       /* REGION_FILE: a reference             */
    struct process    *owner;
    struct address_space *space;    /* the owner's (kept here: the page
                                       cache reaches regions through it,
                                       and it outlives p->space at exit)   */
    struct list_node   cache_node;  /* REGION_FILE: in the cache's list     */
};

struct process {
    uint64_t           magic;
    int64_t            pid;
    char               name[PROGRAM_NAME_MAX];
    /* The working directory: relative paths in file system calls start
     * here. Only the process itself changes it (SYS_CHDIR) - but with
     * threads, one thread may change it while another reads it, so it is
     * only read and written under cwd_lock, through process_get_cwd and
     * process_set_cwd (a torn copy would name a directory that never
     * was). */
    char               cwd[FILE_PATH_MAX];
    struct spinlock    cwd_lock;
    /* Where it was loaded from ("/bin/spin") and how it was started
     * ("spin busy": its arguments joined by spaces, cut to fit - see
     * command_line_cut). Set at spawn, never changed: shown by a task
     * manager (SYS_STATS, STATS_PROCESS). */
    char               path[FILE_PATH_MAX];
    char               command_line[PROCESS_DETAIL_TEXT_MAX];
    bool               command_line_cut;
    /* Its environment as given at its start (proc/environment.h). Set at
     * spawn, never changed; its children inherit it. */
    struct spawn_env   environment;

    struct address_space *space;    /* NULL once the process has exited     */
    /* The program file its image is mapped from, open with writing denied
     * (exec_policy_open_image); closed with its memory. NULL if none. */
    struct vfs_file   *image_file;
    struct thread     *thread;      /* its FIRST thread (we hold its handle) */

    /* Its threads (struct thread, process_node) that have not left it
     * yet, the first one included. Protected by the process lock. */
    struct list_node   threads;
    uint32_t           thread_count;    /* entries in `threads`             */
    int16_t            account_slot;    /* K861: its account's use (process.c
                                         * account_uses), -1: not counted */
    int16_t            agent_slot;      /* its agent's use (agent_uses), -1 */
    /* CPU time of threads that have left, in ns (process_cpu_time_ns adds
     * the live ones'). */
    uint64_t           ended_threads_ns;
    /* The power kit (docs/POWER.md), under the process lock: wake-ups of
     * threads that have left (live ones' are in their threads), the
     * ESTIMATED package energy charged to it, and its CPU time at the
     * last estimate round (process_energy_round). */
    uint64_t           ended_wakeups, ended_timer_wakeups;
    uint64_t           energy_uj;
    uint64_t           energy_mark_ns;
    uint64_t           energy_round_ns;     /* the round's share, between passes */
    /* The exit group (above): set by the first thread in process_exit. */
    bool               exiting;
    /* Why it was killed: the exit code its threads end with on their way
     * back to user mode. Set by the FIRST kill only (process_kill_because,
     * under the process lock), so a SYS_KILL already pending keeps
     * EXIT_KILLED even if a refused touch comes after (and the other way
     * round). 0: no kill yet. Read atomically. */
    int                kill_exit_code;
    /* A thread left: THREAD_JOIN and the exiter wait here. */
    struct wait_queue  threads_changed;
    /* SYS_SCHED: the priority all its threads run at (SCHED_PRIORITY_*),
     * and whether it is suspended. Changed under the process lock. */
    uint8_t            priority;
    bool               suspended;
    /* Held by its agent's pause (audit 8, K980): a state of its own, so
     * SCHED_RESUME (which clears `suspended`) can't undo the person's
     * pause; only the agent's resume (agents.c set_paused) clears it.
     * Changed under the process lock. */
    bool               agent_held;
    struct wait_queue  resume_waiters;  /* its threads while suspended      */

    struct rwsem       memory_lock; /* the regions and the counts: faults
                                       read, every change writes (K831)   */
    /* An agent's program (K430 review): held by SYS_MEMORY's file map from
     * taking the file's handle until the mapping is added, and by a
     * revocation from closing the handles until it has looked at the
     * mappings - so a map can't slip in between (a handle taken just
     * before it closed, its mapping added after the look). Only agents'
     * programs take it; before memory_lock. */
    struct mutex       agent_map_lock;
    /* K1433: the last messages from agents' programs this process took
     * off a port (the agent and the sender's pid as the kernel stamped
     * them; agent 0 = an empty slot), each good for ONE "refused by a
     * service" record (AGENT_SERVICE_REFUSED): a service can only record
     * a refusal for an agent that really asked it something. Under
     * agent_senders_lock. */
#define PROCESS_AGENT_SENDERS 16
    struct spinlock    agent_senders_lock;
    struct {
        uint32_t agent;
        int64_t  pid;
    }                  agent_senders[PROCESS_AGENT_SENDERS];
    uint32_t           agent_senders_next;
    struct port_charge *port_charge;    /* its queued port messages (port.c) */
    struct list_node   regions;
    struct region_tree region_tree; /* the same regions, by address      */
    /* Set (for good) when its first shared region is added - a shared
     * memory object or a shared file mapping (add_region, memory_lock
     * written). Until then every word of its memory is private, and a
     * futex key needs no look at the regions and no memory_lock: an mmap
     * or munmap in progress doesn't stall the program's unlocks (K865).
     * Read without a lock (acquire, against add_region's release). */
    bool               had_shared_memory;
    /* Pages that have RAM right now: its own (private_pages), and all
     * mapped ones, shared memory and file cache pages included
     * (mapped_pages). Atomic: the page cache changes them too, when it
     * evicts a page from a mapping. */
    size_t             private_pages;
    size_t             mapped_pages;
    /* Its private pages compressed now (K851, docs/COMPRESSED_MEMORY.md):
     * no RAM of their own, still promised. Atomic: faults bring them back
     * under memory_lock read. */
    size_t             compressed_pages;
    /* The compressor's place in it (memory_lock read; one compressor at a
     * time, process_compress_memory): where the next walk starts, and
     * when the last walk over all of it ended (a page not used since
     * then is cold). */
    uintptr_t          compress_cursor;
    uint64_t           compress_pass_ms;
    size_t             committed_pages; /* promised (mm/user_memory.h)    */
    size_t             touch_committed_pages; /* of those, the pages of
                                           MEMORY_ON_TOUCH mappings that
                                           have RAM or are compressed
                                           (memory_lock written, or read +
                                           touch_lock)                    */
    /* Faults run side by side under memory_lock read (K831): their
     * promises on touch change committed_pages and touch_committed_pages
     * under this. */
    struct spinlock    touch_lock;
    size_t             reserved_pages;  /* in all regions: the address
                                           space it set aside             */
    /* Its page tables (audit MM-3): promised like its memory, charged to
     * its resource group, counted in its out-of-memory score. The count
     * is atomic (charged under the space's lock, given back after it). */
    struct vmm_table_account table_account;
    size_t             table_pages;
    size_t             region_count;
    uint64_t           next_mapping_id;

    struct handle_table handles;

    /* Protected by the global process lock (process.c). */
    struct process    *parent;      /* NULL: started by the kernel          */
    struct list_node   children;
    uint32_t           child_count;     /* entries in `children`            */
    /* THE INPUT BARRIER'S FAMILY (K437; proc/syscall_input.c): the pid of
     * the program whose input grab this one counts under - set on a
     * program and everything it started when it opens the input
     * (process_input_family_mark), handed to each child at spawn, never
     * changed by re-parenting. 0: none. */
    int64_t            input_family;
    /* The family an open in progress would give (K437 review): marked
     * before the grab, made `input_family` only if the grab succeeds and
     * cleared either way (process_input_family_settle), so a failed open
     * never takes a program out of the family of the grab it is under.
     * Handed to children at spawn like `input_family`. 0: none. */
    int64_t            input_family_pending;
    bool               system_program;  /* loaded from /bin (boot image)    */
    /* Started by the root dialog, or by a process that was (SPAWN_ROOT_TASK):
     * set at spawn, never cleared, handed to every child. */
    bool               root_task;
    /* Starts refused to it as a root task (root_task_spawn_check): the
     * first ROOT_TASK_REFUSALS_LOGGED are logged whole, then only a count
     * every ROOT_TASK_REFUSALS_EVERY, so a loop can't flood the log. */
    uint32_t           root_task_refusals;
    /* The network (net/netaccess.h; docs/AI.md FR-05, G7): set at spawn,
     * never changed - an enum net_access, from its installed app's
     * `network` line or its parent's refusal; `net_app` names the app
     * whose rule it follows ("" for none). */
    uint8_t            net_access;
    bool               net_logged;      /* said once in the log (netaccess.c) */
    bool               clear_id_logged; /* an unwritable clear-ID word, said once
                                         * in the log (syscall_thread.c, G4b)   */
    char               net_app[33];         /* APPS_NAME_MAX + 1             */
    /* Its image is in net_app's own folder (the app itself, not a program
     * the app started, which only inherits the name for the network log):
     * the microphone's subject (drivers/audio/mic_access.c) counts only
     * this as "app:NAME". Set at spawn with net_app, never changed. */
    bool               net_app_own;
    /* Who it runs as (proc/cred.h): set at spawn, never changed. */
    struct cred        cred;
    struct list_node   sibling_node;
    struct list_node   all_node;
    enum process_state state;
    int                exit_code;
    struct wait_queue  exit_waiters;
    uint32_t           references;
    bool               handle_released;
    /* A SYS_WAIT is collecting it (process_claim_collect): another waiter
     * of the same program skips it. Under process_lock. */
    bool               collecting;
    uint64_t           start_ms;        /* uptime when it was spawned      */
    /* Who ended it with process_end() (a task manager): that program's
     * pid, or 0 (it was not ended that way; -1: by the kernel itself).
     * Lets the session tell "the user ended the desktop from a task
     * manager" (start it again) from "the user left it" (session.c). */
    int64_t            ended_by;
    uint64_t           end_ms;          /* uptime when it ended (0: running) */
    /* Its service group (abi/process.h): its parent's, or its own pid if
     * it was started by the kernel or with SPAWN_NEW_GROUP. Set at spawn,
     * never changed. */
    int64_t            group;
    /* Its resource group (sched/rgroup.h): limits and counters it shares
     * with the other members, or NULL (none). Its parent's, or the one
     * named at spawn (process_spawn_grouped); set before it runs, never
     * changed, one reference held until the process is freed - so the
     * scheduler may follow it without a lock. */
    struct rgroup     *rgroup;
    /* Started with SPAWN_SESSION_MANAGER (docs/SERVICES.md section 7). */
    bool               session_manager;
    /* Started with SPAWN_NET_SERVICE (docs/SERVICES.md section 12). */
    bool               net_service;
    /* Started with SPAWN_ACCOUNT_SERVICE (docs/SERVICES.md section 13):
     * may attach as the account service, and is protected as securityk
     * is (security_process_protected). */
    bool               account_service;
    /* Started with SPAWN_DISK_SERVICE (docs/SERVICES.md section 15). */
    bool               disk_service;
    /* A service: started by process 1, or by a service - but not what
     * the session manager starts for the person (the login screen, the
     * desktop). A logout ends everything else (session/session.c). */
    bool               service;
    /* Its chosen memory band (K835, abi/process.h MEMORY BANDS):
     * MEMORY_BAND_APPS or _BACKGROUND; under the process lock. The band
     * it is in is process_memory_band's (a service is SYSTEM; the front
     * app FRONT). */
    uint8_t            memory_band;
    /* A child of it ended (SYS_WAIT with pid -1 waits here). Under the
     * process lock. */
    struct wait_queue  child_waiters;
    /* K14: bytes through its file and socket calls (PROCESS_IO_*), atomic. */
    uint64_t           io_bytes[4];
    /* File lock records charged to it (fs/lock.c, under that file's lock
     * table lock; each record holds a reference to the process). */
    uint32_t           file_locks;
    /* Of those, held by the program itself (FILE_LOCK_PROCESS, K237;
     * same lock): its handle closes and its end drop them. */
    uint32_t           posix_locks;
    /* Its console when it runs in a terminal window (proc/terminal.h),
     * else NULL (the real console). Inherited at spawn - from the parent,
     * or from the kernel thread that starts it (a terminal's shell) - and
     * held (a reference) until the descriptor is freed. */
    struct terminal   *terminal;
    /* Started with SPAWN_BACKGROUND (K1066): a background job of its
     * console (the screen's, or `terminal`'s). Set before it runs, never
     * changed. */
    bool               background;
    /* The shell of its terminal window (process_spawn_terminal_shell):
     * its end hangs the terminal up, and the kernel collects it - its
     * parent, the window's program, is never asked to. Set at spawn,
     * never changed. */
    bool               terminal_shell;
    /* It wrote text for the screen only (CONSOLE_WRITE_SCREEN_ONLY: the
     * recovery key, /bin/homes): its end wipes that text from the screen
     * and the scrollback (console_forget_secrets, K1220). Set by its own
     * system call, read at its end. */
    bool               secret_on_screen;
    /* Signals (proc/signal.h): actions, what is pending for the whole
     * process, a polite stop in progress. Under signals.lock. */
    struct process_signals signals;
    /* Standard input, output and error REDIRECTED to its handles 0, 1, 2
     * (abi/pipe.h, PIPE_SPAWN): bit i set = console calls use handle i.
     * Set before the first thread runs, never changed. */
    uint8_t            std_redirected;
    /* The objects installed as its standard handles at spawn - compared,
     * never used (no reference held): a handle number reused later for
     * something else is not one of them (process_std_inheritable). */
    const struct kobject *std_installed[3];
    /* K144: its SYS_LOG rate limit (proc/program_log.c), under that
     * file's lock. Zeroed: a full bucket. */
    struct program_log_bucket log_bucket;

    /* How to start: filled in by process_spawn for the first jump. */
    uint64_t           start_entry;
    uint64_t           stack_top;    /* USER_STACK_TOP minus a random amount */
    uint64_t           map_base;     /* USER_MAP_START plus a random amount  */
    uint64_t           start_stack;
    uint64_t           start_argc;
    uint64_t           start_argv;
};

/* Largest program file process_spawn will load - from /bin or an
 * installed app's folder alike. A program's pages come from the file's
 * page cache when first touched (proc/elf_file.c), so the size costs no
 * memory by itself; the cap only keeps out nonsense. 128 MiB: the
 * wordcraft-cli app (Kovalen-apps; Rust step 3, docs/RUST.md section 9)
 * is 74 MB as shipped, all of a document engine with its fonts; 16 MiB,
 * the old cap, refused it. Its KTESTs (proc/wordcraft_test.c) start it. */
#define PROGRAM_FILE_MAX   (128u << 20)

/*
 * Start `program` - a name in /bin ("hello") or a full path
 * ("/disk/apps/hello") - with the given arguments (kernel
 * strings; argv[0] is conventionally the program name). `parent` is the
 * process starting it, or NULL for the kernel.
 * On success returns 0 and *out = the new process, with a reference for
 * the creator: kernel callers must later process_release() it; for a user
 * parent, the reference lives in the parent's list of children.
 * Errors: -ENOENT, -ENOEXEC, -E2BIG, -ENOMEM, -EIO (and other file errors).
 */
int  process_spawn(const char *program, const char *const *argv, size_t argc,
                   struct process *parent, struct process **out);
/* The same, starting in working directory `cwd` (absolute) instead of the
 * parent's (or "/"). Relative program paths ("tools/x") start from cwd. */
int  process_spawn_in(const char *program, const char *const *argv, size_t argc,
                      struct process *parent, const char *cwd, struct process **out);
/* The same, with SPAWN_* flags. SPAWN_FOREGROUND makes it the foreground
 * process (process_set_foreground) before it starts running. */
#define SPAWN_FOREGROUND  (1u << 0)
/* SPAWN_PROTECTED: the protected security service (security/security.h,
 * S4) - only the kernel passes it, only for /bin/securityk. */
#define SPAWN_PROTECTED   (1u << 1)
/* SPAWN_INIT: it is process 1, the service manager (docs/SERVICES.md
 * section 2): nobody may end or signal it, it adopts orphans, and its
 * end stops the kernel. Only one at a time (-EBUSY); the kernel passes it
 * once, at the end of the boot (and the tests, see process_init_test_*). */
#define SPAWN_INIT        (1u << 2)
/* SPAWN_NEW_GROUP: its service group is its own pid (abi/process.h). */
#define SPAWN_NEW_GROUP   (1u << 3)
/* SPAWN_SESSION_MANAGER: the session service (docs/SERVICES.md section 7). */
#define SPAWN_SESSION_MANAGER (1u << 4)
/* SPAWN_HOLD: *out comes with one more reference, taken before anyone
 * else can see the process, which the caller drops with process_put. A
 * caller whose parent may collect the child at any moment (another thread
 * calling SYS_WAIT) keeps a valid pointer this way. */
#define SPAWN_HOLD        (1u << 5)
/* SPAWN_NET_SERVICE: may attach as the network service (abi/netservice.h). */
#define SPAWN_NET_SERVICE (1u << 6)
/* SPAWN_ACCOUNT_SERVICE: the account service (abi/accountservice.h):
 * /bin/accountk from the boot image only, protected from its first
 * instruction. */
#define SPAWN_ACCOUNT_SERVICE (1u << 7)
/* SPAWN_DISK_SERVICE: may attach as the disk service (abi/volume.h's
 * DISK_SVC_*): /bin/diskk from the boot image only. */
#define SPAWN_DISK_SERVICE (1u << 8)
#define DISK_SERVICE_PROGRAM "diskk"
/* SPAWN_BOOT_IMAGE (K539, the root dialog's "run this program as root"):
 * only a program whose file - the one really opened, links resolved - is
 * on the read-only boot image, directly in /bin (exec_policy_boot_image):
 * not an installed app, not a file on a disk, not one in a folder under
 * /bin. Anything else is refused (-EPERM) before the process exists. */
#define SPAWN_BOOT_IMAGE (1u << 9)
/* SPAWN_NO_TERMINAL (K539 review): no console of the starter's - not its
 * parent's, not the starting thread's terminal window. The root dialog's
 * detached start; its output goes nowhere a person's window shows. */
#define SPAWN_NO_TERMINAL (1u << 10)
/* SPAWN_ROOT_TASK (K539 final review, owner 25 December 2026): the
 * root dialog's program and everything it starts carry the `root_task`
 * mark (struct process), which no child can drop. A process with the mark
 * may start only the boot image's own /bin programs on the root dialog's
 * allow-list, under its argument rules (abi/syscall.h,
 * login_root_program_rule / login_root_arguments_rule); anything else is
 * refused (-EPERM) and logged whole, with the rule. Only the kernel sets
 * the flag (rootrun_start_program); no system call passes it. */
#define SPAWN_ROOT_TASK (1u << 11)
/* SPAWN_BACKGROUND (K1066, PROCESS_SPAWN_BACKGROUND): a shell's
 * background job (kosh's `prog &`). It and everything it starts are NOT
 * in the foreground of its console, even though its parent is: the
 * foreground walk up the tree (in_foreground_locked, process_in_job)
 * stops at it unless it is itself the foreground. So a background job
 * can't read the shell's keys, grab the keyboard or use the
 * foreground's other rights. Refused with SPAWN_FOREGROUND (-EINVAL). */
#define SPAWN_BACKGROUND (1u << 12)
/* Every SPAWN_* flag: any other bit is refused (-EINVAL). A new flag goes
 * in here, and the tests take their "unknown flag" from outside it. */
#define SPAWN_KNOWN_FLAGS (SPAWN_FOREGROUND | SPAWN_PROTECTED | SPAWN_INIT | SPAWN_NEW_GROUP | \
                           SPAWN_SESSION_MANAGER | SPAWN_HOLD | SPAWN_NET_SERVICE |       \
                           SPAWN_ACCOUNT_SERVICE | SPAWN_DISK_SERVICE | SPAWN_BOOT_IMAGE | \
                           SPAWN_NO_TERMINAL | SPAWN_ROOT_TASK | SPAWN_BACKGROUND)
int  process_spawn_flags(const char *program, const char *const *argv, size_t argc,
                         struct process *parent, const char *cwd, unsigned flags,
                         struct process **out);
/* The same, running as `cred` instead of as the caller (cred_current():
 * a program's children run as it does). The program file must be one the
 * new process may run: r and x for `cred` (else -EACCES). */
int  process_spawn_as(const char *program, const char *const *argv, size_t argc,
                      struct process *parent, const char *cwd, unsigned flags,
                      const struct cred *cred, struct process **out);
/*
 * The same, with REDIRECTED standard handles (abi/pipe.h): std->object[i]
 * (if not NULL) becomes the new program's handle i with std->rights[i],
 * and its console calls use it. With std == NULL a program's child gets
 * the parent's redirections (as a Unix child gets its file descriptors
 * 0-2). The objects are only borrowed: the child takes its own references.
 */
struct kobject;
/*
 * May `object` (with `rights`, in p's handle `slot` 0-2) become a child's
 * standard handle `slot`? Only a pipe end or a file going the right way
 * (READ for input, WRITE for output), and only if it may leave p at all:
 * RIGHT_TRANSFER, or it is the very object p was given as that standard
 * handle when it started. A port, a thread or a display handle that
 * happens to sit in slot 1 never goes (G4 review). The rights the child
 * gets: the direction's right, plus RIGHT_TRANSFER if p had it.
 */
bool process_std_inheritable(const struct process *p, int slot, const struct kobject *object,
                             uint32_t rights, uint32_t *child_rights);

struct spawn_std {
    struct kobject *object[3];
    uint32_t        rights[3];
    /* K990: for a caller that is an agent's program, its agent and how
     * many of its grants had been taken back BEFORE the objects were
     * taken from its table (pipe_spawn_std_get). A revocation in between
     * closed them in the caller's table but never saw the child's, so
     * the child's copies are judged again before it starts. Without
     * `counted` (made elsewhere) an agent child's are always judged. */
    bool            counted;
    uint32_t        agent;
    uint64_t        revocations;
};
int  process_spawn_with(const char *program, const char *const *argv, size_t argc,
                        struct process *parent, const char *cwd, unsigned flags,
                        const struct cred *cred, const struct spawn_std *std,
                        struct process **out);
/* The same with an environment (proc/environment.h; borrowed, copied):
 * NULL = the parent's (if the child runs as the parent's account) or the
 * account's default one. */
int  process_spawn_env(const char *program, const char *const *argv, size_t argc,
                       struct process *parent, const char *cwd, unsigned flags,
                       const struct cred *cred, const struct spawn_std *std,
                       const struct spawn_env *env, struct process **out);
/* The same, in resource group `group` (sched/rgroup.h; NULL: the
 * parent's, as every other spawn). The process holds a reference to it
 * for its whole life. */
struct rgroup;
int  process_spawn_grouped(const char *program, const char *const *argv, size_t argc,
                           struct process *parent, const char *cwd, unsigned flags,
                           const struct cred *cred, const struct spawn_std *std,
                           const struct spawn_env *env, struct rgroup *group,
                           struct process **out);
/* K1242: what a new program's signals start as (PROCESS_SPAWN_SIGNALS):
 * its first thread's mask and the signals at SIGNAL_IGNORE. */
struct spawn_signals {
    uint64_t blocked;
    uint64_t ignored;           /* never SIGKILL: the caller checked */
};
/*
 * The same, AS AN AGENT (security/agents.h, docs/AGENTS.md): the new
 * program's cred carries `agent` - or with AGENT_INHERIT, as every other
 * spawn does, its parent's (the calling kernel thread's without a
 * parent). An agent is never dropped: a program of agent A starting one
 * "as" another agent, or as nobody, gets -EPERM / A. -ESRCH: no such
 * agent; -EPERM: `cred` is not its owner's account; -ECANCELED: it was
 * stopped. A paused agent's new program starts suspended.
 */
/* For tests (K990): a one-shot hook a new agent program's start calls
 * after its standard handles were taken and before they are installed. */
void process_test_std_hook(void (*hook)(void));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool process_test_std_hook_disarm(void);
#define AGENT_INHERIT 0u
int  process_spawn_agent(const char *program, const char *const *argv, size_t argc,
                         struct process *parent, const char *cwd, unsigned flags,
                         const struct cred *cred, const struct spawn_std *std,
                         const struct spawn_env *env, struct rgroup *group, uint32_t agent,
                         struct process **out);
/* The same, the child's signals set as `signals` says (NULL: nothing
 * blocked, nothing ignored, as every other spawn). */
int  process_spawn_signals(const char *program, const char *const *argv, size_t argc,
                           struct process *parent, const char *cwd, unsigned flags,
                           const struct cred *cred, const struct spawn_std *std,
                           const struct spawn_env *env, struct rgroup *group, uint32_t agent,
                           const struct spawn_signals *signals, struct process **out);
/*
 * The shell of a terminal window (proc/terminal.c, SYS_TERMINAL_OPEN;
 * audit 13): `program` started as every program a process starts -
 * `parent` (the window's program) is its parent, so every rule a parent
 * hands on applies to it and to all it starts (the root dialog's
 * root_task, the app's network refusal, the resource group, the memory
 * band, the input family, the agent) - running as `cred`, in `cwd`, with
 * `terminal` as its console instead of the parent's and no standard
 * handle of the parent's. It is the terminal's foreground before its
 * first instruction; its end hangs the terminal up, and the programs
 * left in it get SIGHUP (terminal_shell_ended). The kernel collects it
 * when it ends (struct process, terminal_shell). *out: a reference of
 * the caller's (process_put it), not the creator's.
 */
struct terminal;
int  process_spawn_terminal_shell(const char *program, struct process *parent,
                                  const struct cred *cred, const char *cwd,
                                  struct terminal *terminal, struct process **out);
/* SIGHUP, as the kernel, to every live program whose console is
 * `terminal`, except `except` (its shell, ending): the terminal was hung
 * up under them. The number signalled. */
size_t process_terminal_hang_up(struct terminal *terminal, int64_t except);
/* Up to `max` running programs of agent `agent` with a pid above `after`,
 * in pid order, each with a reference (process_put): for walking all of
 * them in pieces without the process lock. */
size_t process_agent_hold(uint32_t agent, int64_t after, struct process **out, size_t max);
/* Who `p` runs as. */
struct cred process_cred(const struct process *p);
/* A consistent copy of p's working directory, and changing it (see
 * struct process: cwd). */
void process_get_cwd(struct process *p, char out[FILE_PATH_MAX]);
void process_set_cwd(struct process *p, const char *path);

/* Wait for `p` to finish, until `deadline` (in timer ticks; WAIT_FOREVER:
 * no limit; timer_ticks(): just check), interruptibly if asked.
 * 0 (and *exit_code), -ETIMEDOUT or -EINTR. */
int  process_wait(struct process *p, int *exit_code, bool interruptible, uint64_t deadline);

/* Give back the creator's reference (the exit code is no longer wanted). */
void process_release(struct process *p);

/*
 * SYS_WAIT's collection, one waiter only (audit 2: two threads waiting
 * for the same child both released it, and the second release
 * panicked). claim: true for the one waiter that may now release the
 * ended child `p`, false if it is taken or already released. unclaim
 * hands it back (its exit code could not be delivered).
 */
bool process_claim_collect(struct process *p);
void process_unclaim_collect(struct process *p);

/* Make `p` stop: it exits with EXIT_KILLED as soon as it would return to
 * user mode, even if it's waiting for something - SIGKILL, which no
 * handler can catch. 0 or -ESRCH (finished). */
int  process_kill(struct process *p);
/* Print each of p's threads: its state, the wait queue it sleeps on, the
 * system call it is in (number, first arguments, where in the program)
 * and, if it is not running, its kernel call chain. For a program that
 * hangs - a test prints it at its time-out, before the kill (K823). A
 * thread that starts running during the walk may show a chain that is
 * already out of date; nothing is changed. */
void process_report_threads(struct process *p);
/* The same, ending it with `code` (EXIT_OUT_OF_MEMORY from mm/fault.c) -
 * unless a kill is already pending, whose reason is kept. 0, -ESRCH, or
 * -EPERM for process 1 (only the kernel's end). */
int  process_kill_because(struct process *p, int code);

/*
 * End ANY program, on behalf of `caller` (a task manager; NULL = the
 * kernel itself). Unlike process_kill - which the kernel and SYS_KILL use
 * on a process they already hold, i.e. a child - this looks the program
 * up by pid, so it is the one place that decides who may end whom:
 *
 *   - nobody ends itself this way: a program has exit()       -EINVAL
 *   - the pid must name a program that is still running
 *     (unknown, or already finished)                           -ESRCH
 *   - it is still being started (no thread yet): try again    -EAGAIN
 *   - the caller's own children: always allowed (as SYS_KILL)
 *   - another user's program: only if the caller runs as root
 *     (a program of `user` can't end root's)                   -EPERM
 *   - any other program: only if the caller is in the
 *     FOREGROUND, i.e. it is what the person at the keyboard
 *     is using (the desktop and the programs it started, or
 *     the program the console runs). A program running unseen
 *     in the background can't end other people's work.          -EPERM
 *
 * The user rule is security (proc/cred.h); the foreground rule is about
 * mistakes. Every process is
 * a user program (kernel threads are not processes), so the kernel itself
 * can't be ended this way. Ending the desktop is allowed: the session
 * starts it again (session/session.c), the same as after a crash.
 *
 * It is a POLITE stop (proc/signal.h, K3): the program gets SIGTERM,
 * and if it is still running SIGNAL_GRACE_MS (5 s) later, it is killed
 * (process_kill). A program that has no SIGTERM handler - most - ends at
 * once, exactly as with process_kill (same path, same cleanup, exit code
 * EXIT_KILLED); one that handles it may save its work and exit as it
 * likes. `ended_by` records the caller. Returns 0 when the program was
 * told to stop (it finishes a moment later - wait for it if that
 * matters).
 */
int  process_end(struct process *caller, int64_t pid);
/* `ended_by` of `p` (see struct process): 0 unless process_end ended it. */
int64_t process_ended_by(struct process *p);

/* Another reference to `p`, which the caller already holds one to. */
void process_get(struct process *p);
/* Run fn(p, context) holding the process lock (interrupts off: fn must
 * not sleep): p's state, `exiting` and thread list hold still meanwhile.
 * For the signal code, which must see all of a program's threads. */
void process_with_lock(struct process *p, void (*fn)(struct process *p, void *context),
                       void *context);

/* Find a live or zombie process by id (new reference: process_put it). */
struct process *process_find(int64_t pid);

/* Is `p` the process `pid`, or started by it (directly or not)? */
bool process_descends_from(struct process *p, int64_t pid);

/*
 * The input barrier's family (K437; proc/syscall_input.c). Parent links
 * alone lose a program's children once it ends (they go to process 1),
 * so the barrier can't follow them: a barred program could hand the
 * foreground to its child, end, and the child grab the input again.
 *
 * process_input_family_mark(p): p and every live program it started
 * (directly or not, by the parent links now) are marked as p's family,
 * pending: their children inherit the mark at spawn, wherever they are
 * re-parented later. Called by SYS_INPUT_OPEN before the grab, so
 * everything that can still be in front while p holds the input carries
 * the mark. One pass over the process list (a parent always has a
 * smaller pid than its child, and the list is sorted by pid).
 *
 * process_input_family_settle(p, grabbed): ends p's mark. grabbed: every
 * program carrying it is p's family for good; not grabbed (the open
 * failed): the mark is dropped and each keeps the family it had - a
 * child's failed open must not take it out of its parent's (K437 review).
 * SYS_INPUT_OPEN serialises mark ... settle, so one mark is out at once.
 *
 * process_in_input_family(p, pid): is `p` the program `pid`, started by
 * it by the parent links, or marked (for good or pending) as its family?
 * (pid 0: false.)
 */
void process_input_family_mark(struct process *p);
void process_input_family_settle(struct process *p, bool grabbed);
bool process_in_input_family(struct process *p, int64_t pid);
void process_put(struct process *p);

/* The calling thread's process (NULL for kernel threads). */
struct process *process_current(void);

/* The CPU time all of `p`'s threads have used, in ns of the clock, those
 * that have left included (SYS_CLOCK's process CPU-time clock). */
uint64_t process_cpu_time_ns(struct process *p);

/* End the calling process. Never returns. */
__attribute__((noreturn)) void process_exit(int exit_code);

/* A CPU exception in user mode: report it and end the process. */
/* fault_address: CR2 as read on entry (page faults), else 0. */
__attribute__((noreturn)) void process_crash(const struct interrupt_frame *frame,
                                             uint64_t fault_address);

/* The last crash report's place and callers, "f+0x3 < g+0x10 < main+0x5"
 * (innermost first), if the last program to crash was process `pid`. For
 * the tests. */
#define PROCESS_CRASH_TRACE_MAX 512
bool process_last_crash(int64_t pid, char *trace, size_t size);

/* Called on every return to user mode: acts on a pending kill (the
 * thread leaves, or the whole program ends), waits while the program
 * is suspended, and delivers signals (proc/signal.h) into `frame` - the
 * program's registers at the top of the kernel stack. `frame` is NULL
 * before a thread's very first entry (signals then wait for the next
 * return). */
struct interrupt_frame;
void process_return_to_user_check(struct interrupt_frame *frame);

/* System calls made from the last two bytes of user space, which can't
 * return there and end the program instead (syscall.c, K872). */
uint64_t syscall_refused_at_the_edge(void);

/* --- threads (SYS_THREAD; see abi/thread.h) --- */

/* Make another thread in `p` (the caller's process) that will start at
 * user address `entry` with `argument` in rdi, its stack pointer at
 * `stack_top` and its FS base at `tls`. It counts as one of p's threads at
 * once but does not run until process_thread_start (or is undone with
 * process_thread_abandon) - so the caller can first give it a handle,
 * and fail cleanly if there is none. *out holds the creator's reference
 * (release with thread_detach). -EAGAIN (limits), -ENOMEM, -ESRCH (the
 * process is ending). The addresses must already be checked. */
int  process_thread_add(struct process *p, uint64_t entry, uint64_t argument,
                        uint64_t stack_top, uint64_t tls, struct thread **out);
void process_thread_start(struct thread *t);
/* Undo process_thread_add of a thread that never started (frees it). */
void process_thread_abandon(struct process *p, struct thread *t);
/* End the calling thread (the whole program if it is the last). */
__attribute__((noreturn)) void process_thread_exit(int exit_code);
/* Wait until thread `t` of `p` has left the process: 0 and its exit code,
 * -ETIMEDOUT or -EINTR (deadline in ticks, WAIT_FOREVER). */
int  process_thread_join(struct process *p, struct thread *t, int *exit_code,
                         uint64_t deadline);

/* --- priorities and suspending (SYS_SCHED) --- */

/* K861, for the tests: the processes and threads account `uid` holds
 * now (0, 0 for root and the system accounts: not counted). */
void process_account_use(uint32_t uid, uint32_t *processes, uint32_t *threads);
bool process_test_use_entry_kept(void);    /* tests only (K861) */
bool process_test_use_table_full_refuses(void);    /* tests only (K966) */
/* The same for agent `agent`'s programs (AGENT_PROCESS_MAX). */
void process_agent_use(uint32_t agent, uint32_t *processes, uint32_t *threads);

/* Priority of `p` (SCHED_PRIORITY_*). */
uint8_t process_priority(struct process *p);
/* Set the priority of `p` and all its threads (permission checks are
 * the caller's: see sys_sched). -ESRCH if it has finished. */
int  process_set_priority(struct process *p, uint8_t priority);
/* The same; with `only_lower`, -EPERM if `priority` is above the one it
 * has - compared and set under one lock (K859: an agent only lowers). */
int  process_set_priority_checked(struct process *p, uint8_t priority, bool only_lower);
/* The priority a new program starts at: its parent's, but never above
 * NORMAL for a program of an agent (`agent` != 0; K859). */
uint8_t process_start_priority(uint8_t parent_priority, uint32_t agent);
/* Suspend or resume `p`. -ESRCH if it has finished. A resume clears only
 * this suspension: a program held by its agent's pause stays held. */
int  process_set_suspended(struct process *p, bool suspended);
/* Hold or release `p` for its agent's pause (security/agents.c only, under
 * its control mutex; K980). -ESRCH if it has finished. */
int  process_set_agent_held(struct process *p, bool held);
/* Is `p` suspended or held by its agent's pause (for tests and the task
 * manager list)? */
bool process_is_suspended(struct process *p);

/* Name thread `tid` of p (0: the calling thread, which must be p's) with
 * `set` (THREAD_NAME_MAX bytes, '\0'-ended and checked by the caller), or
 * read its name into `get` (THREAD_NAME_MAX bytes): exactly one of them.
 * -ESRCH if p has no such live thread. THREAD_SET_NAME (K587). */
int process_thread_name(struct process *p, uint64_t tid, const char *set, char *get);
/* The names of p's live threads, at most `max` of them, into `out`: how
 * many. A snapshot for diagnostics and tests (K587). */
size_t process_thread_names(struct process *p, char (*out)[THREAD_NAME_MAX], size_t max);
/* Number of threads `p` has right now (0 once finished). */
uint32_t process_thread_count(struct process *p);

/*
 * THE FOREGROUND
 * There is one keyboard, so only one program may read it at a time: the
 * "foreground" one (and the programs it starts). The shell makes the
 * program it waits for the foreground; background programs that try to
 * read wait until they are brought forward (or killed). pid 0 = nobody
 * (the shell is reading itself).
 */
void process_set_foreground(int64_t pid);
/* The same, handed over by program `by` (SYS_CONSOLE_MODE's
 * CONSOLE_FOREGROUND_SET, checked there): when `pid` ends, the foreground
 * goes back to `by`. `by` == `pid`: taken back. */
void process_hand_foreground(int64_t pid, int64_t by);
/* The screen console's foreground pid now, and who handed it over. */
int64_t process_foreground(int64_t *handed_by);
/* Wait until `p` may read the console: 0, or -EINTR if it is killed.
 * `gate` (may be NULL): the screen console's gate number the answer was
 * given under (input/tty.h, tty_read_gated: K1066), so a read that waits
 * for keys stops when the foreground moves on. */
int  process_wait_for_foreground(struct process *p, uint64_t *gate);
/* Is `p` (or an ancestor) in the foreground right now? A shell's
 * background job (SPAWN_BACKGROUND) and what it starts are not, though
 * the shell is (K1066). */
bool process_in_foreground(struct process *p);
/* Is `p` job `job` of its console, or inside its tree with no background
 * job of that console in between (K1066)? `job` 0: no. A terminal's
 * foreground check (proc/terminal.c) and job control's. */
bool process_in_job(struct process *p, int64_t job);
/*
 * Is `p` in front of the person at the keyboard (G8d stage 4: lock,
 * logout, su, sudo)? In a terminal window: `p` is in that terminal's
 * foreground (its job, kosh's or the kernel shell's), AND the window's
 * program is in the screen's foreground (the kernel shell's window rule,
 * shell_window_may_act). Without a terminal: process_in_foreground (the
 * text console's job, or a program of the desktop).
 */
bool process_at_keyboard(struct process *p);

/*
 * PROCESS 1 AND SERVICE GROUPS (docs/SERVICES.md sections 2 and 3)
 *
 * Process 1 is the one started with SPAWN_INIT. While it lives:
 *   - process_kill, process_end, signals that would end a program (from
 *     programs and from the kernel's own helpers: logout, "stop all
 *     programs", the out-of-memory killer) refuse it with -EPERM;
 *   - a process that ends gives its children to it (they are its
 *     children from then on, and it gets SIGCHLD for them);
 *   - its end - an exit or a crash, after the crash report - is a kernel
 *     panic naming its exit code.
 */
bool process_is_init(const struct process *p);
/* Process 1 (a new reference), or NULL if none was started. */
struct process *process_init_get(void);
/* May nobody end or signal `p` (process 1, the protected security
 * service)? The one question every "stop it" path asks. */
bool process_unstoppable(const struct process *p);
/* The shutdown (shell/power.h, its PROGRAMS phase): from here on no
 * program starts - every spawn, the kernel's own too, is refused with
 * -ESHUTTINGDOWN (K1106; -EBUSY before) - so the programs it stops are
 * all there are (audit 13).
 * false opens the door again (the tests only: a real shutdown ends in
 * the power going). */
void process_spawns_close(bool closed);
bool process_spawns_closed(void);
/* Is `p` a service (struct process: service)? */
bool process_is_service(const struct process *p);
/* K1433, AGENT_SERVICE_REFUSED. May p record a refusal in an agent's
 * action record? Never an agent's program; process 1; a boot image
 * program started as a service (process_is_service); and the person's
 * transfer service, the boot image's /bin/transferk (docs/TRANSFERS.md:
 * the desktop starts it as the person). */
bool process_may_record_service_refusals(const struct process *p);
/* p took a message off a port that agent `agent`'s program `pid` sent
 * (proc/syscall.c): remembered for one refusal record (the oldest of
 * PROCESS_AGENT_SENDERS forgotten first). */
void process_agent_message_taken(struct process *p, uint32_t agent, int64_t pid);
/* Is such a message remembered? It is used up (true) or there is none. */
bool process_agent_message_use(struct process *p, uint32_t agent, int64_t pid);

/* SYS_WAIT with pid -1 (abi/syscall.h): wait for any child of `me` to
 * end. 0 with a NEW reference to it in *child (still a zombie - the
 * caller collects it with process_release), -ECHILD (it has none),
 * -ETIMEDOUT (none ended before `deadline`; timer_ticks() = just look) or
 * -EINTR. */
int  process_wait_any(struct process *me, uint64_t deadline, struct process **child);

/* PROCESS_STATUS's answer for `p` (running, or ended: also after it was
 * collected, while the caller holds a reference). */
void process_status_get(struct process *p, struct process_status *out);
/* Has `p` ended (a zombie, collected or not)? */
bool process_has_ended(struct process *p);

/* Its service group. */
int64_t process_group(const struct process *p);
/* Running processes in `group`. */
size_t process_group_count(int64_t group);
/* `signal` to every running process in `group` (SIGKILL kills), as the
 * kernel on behalf of `sender_pid`; process 1 and the protected security
 * service are skipped. Returns how many were signalled. */
size_t process_group_signal(int64_t group, int signal, int64_t sender_pid);
/* Kill every process in resource group `g` that `who` may signal (its
 * own account's; root: any), but never process 1 or the protected
 * security service: the processes killed. (PROCESS_RGROUP_KILL.) */
struct rgroup;
size_t process_rgroup_kill(const struct rgroup *g, const struct cred *who, int64_t sender_pid);

/* Tests (K1560): `hook` (NULL: none) is called by every ending process
 * right after it handed its children on - to process 1, or let go of
 * them - with no lock held, in the ending process's last thread. */
void process_orphans_test_hook(void (*hook)(struct process *p));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool process_orphans_test_hook_disarm(void);
/*
 * For the kernel tests only: with a hook set, the end of process 1 calls
 * hook(exit_code) instead of panicking, and process 1 is forgotten (the
 * next SPAWN_INIT may start another). NULL restores the panic.
 */
void process_init_test_hook(void (*hook)(int exit_code));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool process_init_test_hook_disarm(void);
/* For the kernel tests only: forget process 1 (it becomes an ordinary
 * process the test can end). */
void process_init_test_forget(void);

/* --- memory (process_memory.c) --- */

/* Fresh zeroed read/write memory; 0 and *address_out, or -EINVAL/-ENOMEM. */
int  process_map_anonymous(struct process *p, size_t bytes, uintptr_t *address_out);
/* Map a shared memory object. */
int  process_map_shared(struct process *p, struct shm *shm, bool writable,
                        uintptr_t *address_out);
/* Remove a mapping made by one of the two above (all of it, also if
 * SYS_MEMORY split it since), by its start address. */
int  process_unmap(struct process *p, uintptr_t address);

/* SYS_MEMORY (abi/memory.h; argument checks of the system call itself are
 * in syscall_memory.c). `file` is NULL for anonymous memory; `file_rights`
 * are the handle's. Each returns 0 or an error as abi/memory.h says. */
struct memory_map_request;
struct vfs_file;
int  process_map(struct process *p, const struct memory_map_request *request,
                 struct vfs_file *file, uint32_t file_rights, uintptr_t *address_out);
int  process_unmap_range(struct process *p, uintptr_t address, size_t length);
int  process_protect(struct process *p, uintptr_t address, size_t length, uint32_t prot);
int  process_sync(struct process *p, uintptr_t address, size_t length);
int  process_advise_dont_need(struct process *p, uintptr_t address, size_t length);
/*
 * A program's file mappings, for an agent's revocation (K430,
 * security/agents.c): one entry per piece of a mapping, in address
 * order from `from`, the program's own image left out (it is running
 * code, not data it opened). process_file_mappings fills at most `max`
 * and returns how many it filled (`max`: there may be more; call again
 * from past the last start); each entry holds a reference to its cache
 * (page_cache_put it). process_end_mapping
 * removes every piece of mapping `mapping_id` that still maps `cache`
 * (changed shared pages go to the file's cache first, as an unmap): the
 * program's next touch there faults, as at any address nothing maps.
 * true if anything was removed (false: unmapped since).
 */
struct page_cache;
struct process_file_mapping {
    uint64_t           mapping_id;
    struct page_cache *cache;
    uintptr_t          start;           /* its first piece's address now */
    bool               writes_file;     /* shared and may write: a write right */
};
size_t process_file_mappings(struct process *p, uintptr_t from,
                             struct process_file_mapping *out, size_t max);
bool   process_end_mapping(struct process *p, uint64_t mapping_id, struct page_cache *cache);

/* The range is completely mapped by regions SYS_MEMORY may change: 0,
 * -ENOMEM (a hole), -EINVAL (image or stack). For MEMORY_ADVISE. */
int  process_check_range(struct process *p, uintptr_t address, size_t length);
/* Where a new mapping of `pages` pages without an address would go now
 * (first fit above the map base, with guard pages): 0 and *start_out, or
 * -EINVAL / -ENOMEM. Caller holds p->memory_lock. For the tests, which
 * compare it with a plain walk of the regions (region_tree_test.c). */
int  process_memory_free_range_locked(struct process *p, size_t pages, uintptr_t *start_out);

/*
 * A page fault at user `address` of p (its own thread, p's address space
 * active, no locks held: mm/fault.c checks). Gives the page RAM if the
 * access is allowed there. 0 (retry the access), -EFAULT (nothing there,
 * or past the end of a mapped file) or -EACCES (mapped, but not for this
 * access): the program crashes, or the kernel's copy fails; -ENOMEM (no
 * RAM: the program is ended), -EIO (the file could not be read).
 */
int  process_handle_fault(struct process *p, uintptr_t address, bool write, bool exec);
/* K1243: is `address` in a region whose protection refuses this access
 * (a signal's SIGNAL_FAULT_PROTECTION)? False with no region there. */
bool process_fault_refused_by_protection(struct process *p, uintptr_t address, bool write,
                                         bool exec);

/* What a futex at user `address` is keyed by (sync/futex.c): the shared
 * memory object or page cache and the byte offset in it if the word is in
 * shared memory or a shared file mapping (*key_object then holds a
 * reference: release it with process_futex_key_put), else NULL. */
enum futex_key_kind { FUTEX_KEY_PRIVATE, FUTEX_KEY_SHM, FUTEX_KEY_FILE };
enum futex_key_kind process_futex_key(struct process *p, uintptr_t address,
                                      void **key_object, uint64_t *key_offset);
void process_futex_key_put(enum futex_key_kind kind, void *key_object);
/* The serial of a shared key's object (sync/futex.h; the caller holds it). */
uint64_t process_futex_key_serial(enum futex_key_kind kind, const void *key_object);

/* For the page cache: pages of p that got (+) or lost (-) RAM. */
void process_memory_account(struct process *p, int64_t private_delta, int64_t mapped_delta);

/*
 * COMPRESSED MEMORY (K851, docs/COMPRESSED_MEMORY.md). Compress up to
 * `want` cold private pages of p - pages not used since its last full
 * walk, which ended at least PROCESS_COLD_MS ago; with `hard`, any page
 * not used since the bits were last cleared. Never waits for p's memory
 * lock (busy: 0); never compresses securityk or the account service.
 * Returns the RAM given back (pages freed less pool pages taken). Takes
 * the compressor's lock; _locked is for its holder (process_compress_
 * memory).
 */
#define PROCESS_COLD_MS 250
size_t process_compress_cold(struct process *p, size_t want, bool hard);
size_t process_compress_cold_locked(struct process *p, size_t want, bool hard);
/* Tests only: each page is brought back the moment it is compressed. */
void process_compress_race_for_tests(bool on);
/* The same over every program, background band first, the front app last
 * (K835's order); one caller at a time (the others wait). Thread context,
 * no spinlock held; the caller may hold its own memory_lock. */
size_t process_compress_memory(size_t want, bool hard);
/* STATS_COMPRESSED's per-program list: up to `max` running programs with
 * compressed pages. Returns how many were written. */
/* Tests only: promise `pages` to p as a mapping would (compressing cold
 * pages for room unless strict), then give them back. 0 or -ENOMEM. */
int process_commit_for_tests(struct process *p, size_t pages);
struct stats_compressed_process;
size_t process_compressed_list(struct stats_compressed_process *out, size_t max);

/* Map pages at a fixed address (program loading). */
int  process_map_fixed(struct process *p, uintptr_t start, size_t pages,
                       unsigned vmm_flags, enum region_kind kind);
/* Copy into the process's memory through the kernel's view of RAM (works
 * whether or not the process is the one running). The range must be
 * mapped. */
int  process_write_memory(struct process *p, uintptr_t address, const void *data,
                          size_t size);
void process_free_all_memory(struct process *p);
/* Part of a program's image mapped from its file's page cache (debt K90,
 * proc/elf_file.c): `pages` whole pages from page `file_page` of `file`,
 * at `start`, with vmm_flags' rights (VMM_WRITE: private, copied on the
 * first write; VMM_EXEC: executable). Fixed like REGION_IMAGE. 0 or an
 * error, with nothing changed. */
/* Tests only (audit MM-2): a function run in the middle of cutting a file
 * region in two (NULL: none). */
struct page_cache;
void process_memory_set_split_hook_for_tests(void (*hook)(struct page_cache *pc));
/* Called by a fault with memory_lock let go, before it reads a file page
 * (K831); NULL to stop. */
void process_memory_set_unlocked_read_hook_for_tests(void (*hook)(struct process *p));
/* Make the process's page tables count against it (audit MM-3). Called
 * once at spawn, after its resource group is set and before anything is
 * mapped. */
void process_memory_charge_tables(struct process *p);
int process_map_image_file(struct process *p, uintptr_t start, size_t pages,
                           unsigned vmm_flags, struct vfs_file *file, uint64_t file_page);

/* --- for the scheduler --- */
struct address_space *process_address_space(struct process *p);
void process_thread_acquired(struct process *p);
/* The process's thread has been completely cleaned up. Interrupts are off. */
void process_thread_released(struct process *p);

/* --- for `ps` --- */
struct process_info {
    int64_t            pid;
    int64_t            parent_pid;          /* 0 = the kernel */
    char               name[PROGRAM_NAME_MAX];
    enum process_state state;
    int                exit_code;
    size_t             memory_pages;
    int                handles;
    uint32_t           uid;                 /* the account it runs as */
};
/* For crash reports: "'desktop' (process 3)" if the current thread runs a
 * program (true), else false. Safe to call with damaged structures. */
bool process_describe_current(char *out, size_t size);

size_t process_snapshot(struct process_info *out, size_t max);
/*
 * For SYS_PROCESS_LIST: up to `max` programs whose pid is greater than
 * `after_pid`, in increasing pid order. Callers fetch the whole list in
 * pieces (after_pid = the last pid of the previous piece), so no large
 * kernel buffer is needed and the lock is held only briefly per piece.
 */
size_t process_list(struct process_entry *out, size_t max, int64_t after_pid);

/*
 * The power kit (docs/POWER.md, src/drivers/power/): the per-program
 * energy ESTIMATE. One round shares `energy_uj` (the package energy RAPL
 * counted since the last round) among the programs by the CPU time each
 * used since the last round, out of `busy_ns` (every CPU's busy time in
 * the round; the larger of it and the programs' sum is the whole), and
 * charges each share to the program and to its resource group. Returns
 * what the programs got; *programs_ns their CPU time in the round,
 * *ended_ns that of programs that were freed during it (their share is
 * not given to anyone), *whole_ns the whole it was shared out of. With
 * energy_uj 0 it only moves the marks (the first round). Process lock
 * only, no sleeping: the kernel watchdog's thread calls it once a second.
 */
uint64_t process_energy_round(uint64_t energy_uj, uint64_t busy_ns, uint64_t *programs_ns,
                              uint64_t *ended_ns, uint64_t *whole_ns);

/* HWINFO_APP_ENERGY's program and group lists: every program (`all`) or
 * only those of `uid` (the rest summed into others_*). */
struct hwinfo_app_energy;
void process_energy_snapshot(struct hwinfo_app_energy *out, uint32_t uid, bool all);

/* HWINFO_WAKEUPS's program threads: every one (`all`) or only `uid`'s
 * (the rest summed into *hidden, *hidden_timer). Copies up to `max`,
 * returns how many; *total how many there are (listed or not). */
struct hwinfo_wakeup_thread;
size_t process_wakeup_threads(struct hwinfo_wakeup_thread *out, size_t max, uint32_t uid,
                              bool all, size_t *total, uint64_t *hidden,
                              uint64_t *hidden_timer);
/*
 * For SYS_STATS (abi/stats.h): one program in detail, as `asker` may see
 * it (another account's working directory stays hidden unless the asker
 * is root). 0, or -ESRCH if there is no such program (or it has been
 * collected already).
 */
int  process_get_details(int64_t pid, const struct cred *asker, struct process_details *out);
/* The private memory of every program together, in pages (SYS_STATS's
 * memory breakdown). Shared memory is not in it: shm_total_pages(). */
size_t process_private_pages_total(void);

/* K14: count `bytes` (if > 0) of file or network traffic for the calling
 * program; nothing for a kernel thread. */
enum { PROCESS_IO_FILE_READ, PROCESS_IO_FILE_WRITTEN, PROCESS_IO_NET_RECEIVED,
       PROCESS_IO_NET_SENT };
void process_count_io(unsigned kind, int64_t bytes);

/*
 * K94: when RAM runs out at a program's first touch, which program to
 * end - the one holding the most private pages, among those `toucher`
 * may end itself (its own account's; any, for root), never the protected
 * security service. Returns it with a reference (process_put it), or
 * NULL if there is none.
 */
struct process *process_pick_out_of_memory_victim(const struct process *toucher);

/* K835 (abi/process.h, MEMORY BANDS). The band `p` is in now. */
unsigned process_memory_band(const struct process *p);
/* PROCESS_MEMORY_BAND's rules, for `caller`. */
int process_set_memory_band(struct process *caller, int64_t pid, unsigned band);
/* PROCESS_SET_FRONT (the caller checked it owns the screen). */
void process_set_front(int64_t pid);
int64_t process_front(void);
/* SIGMEMORY to every running program in bands 1-3 (at most 256), unless
 * that was done less than 2 s ago or another thread is sending it. True
 * if sent now. Thread context. */
bool process_memory_notice(void);
/* Milliseconds since the last notice went out (UINT64_MAX: never). */
uint64_t process_memory_notice_age_ms(void);
/* How many programs are running (alive, not yet collected). */
size_t process_count(void);
/* Programs being taken apart now: still alive, but ending (a thread is in
 * process_exit) or killed and on their way there. Their memory is about
 * to come back: the leak tests' snapshots wait for 0 (mm/leakcheck.c,
 * K450). */
size_t process_ending_count(void);
int64_t process_pid(const struct process *p);
/* The pid of p's parent now (0: started by the kernel, or adopted by it). */
int64_t process_parent_pid(const struct process *p);

#endif
