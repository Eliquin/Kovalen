/*
 * abi/stats.h - SYS_STATS: read-only numbers about the whole machine, for
 * a task manager (user/programs/taskmgr/). Shared by the kernel and the
 * programs: only fixed-size types, layouts checked below.
 *
 *   op              a                          b                        returns
 *   STATS_MEMORY    struct memory_stats *out   0                        0
 *   STATS_SCHED     struct sched_summary *out  0                        0
 *   STATS_PROCESS   int64_t pid                struct process_details * 0
 *   STATS_THREADS   struct kernel_thread_entry *out   size_t max        how many there are
 *
 * WHY A SEPARATE CALL
 * SYS_SYSTEM_INFO (abi/syscall.h) answers "how much memory is free"; a
 * task manager also wants to know WHERE the rest went - so many pages for
 * the programs, so many for the file cache, the kernel's heap, its page
 * tables. Those numbers live in four different parts of the kernel (the
 * page allocator, the heap, the page tables, the block cache) and in
 * every process. Collecting them is a little more work than a plain
 * "free pages" count, and the structure that holds them is bigger, so it
 * is a call of its own instead of a change to an existing structure that
 * programs already depend on byte for byte.
 *
 * EVERYTHING IS A SNAPSHOT
 * Each number is read under its own owner's lock, one after the other,
 * while the machine keeps running. So the parts of a memory_stats need not
 * add up EXACTLY (a program may have taken a page between two reads); a
 * program that draws them as one bar must clamp (taskmgr's model.c does,
 * memory_composition()). No number is ever torn or nonsense on its own.
 *
 * WHO MAY: anyone - except a process's working directory (cwd below),
 * which only its own account (or root) is told: it can reveal the names of
 * another person's folders; the same for its file and network byte counts
 * (they tell what another person is doing, as /proc/PID/io on Linux). Paths of programs and command lines are
 * public, as `ps` shows them on every Unix. The kernel's threads
 * (STATS_THREADS): their names and states are public too; their CPU time
 * is exact for root only and rounded down to 100 ms for everyone else
 * (KERNEL_THREAD_COARSE), so that a thread which works for one device -
 * the keyboard's, the network's - can't be watched to time what someone
 * types.
 *
 * Errors: -EINVAL an unknown op or a non-zero unused argument, -EFAULT a
 * bad pointer, -ESRCH (STATS_PROCESS) no program with that pid.
 */
#ifndef ABI_STATS_H
#define ABI_STATS_H

#include <stdint.h>

#define STATS_MEMORY    0u
#define STATS_SCHED     1u
#define STATS_PROCESS   2u
#define STATS_THREADS   3u

/*
 * STATS_MEMORY: where the RAM is (all in bytes). How the parts relate:
 *
 *   reported   = what the firmware calls RAM
 *              = not_managed + managed (roughly: see mm/mem_stats.h)
 *   managed    = what the page allocator hands out
 *              = available + everything in use:
 *                  programs + shared + file_cache + kernel_heap
 *                  + page_tables + (the kernel's other pages: thread
 *                  stacks, driver buffers, RAM-disk files... - not counted
 *                  separately, so: managed - available - the rest)
 */
struct memory_stats {
    uint64_t reported;          /* RAM in the firmware's memory map          */
    uint64_t managed;           /* handed out by the page allocator          */
    uint64_t available;         /* managed and free right now                */
    uint64_t not_managed;       /* reported - managed: the kernel image, boot
                                 * modules, firmware data, the allocator's
                                 * own bitmap, broken RAM                    */
    uint64_t peak_used;         /* the most managed RAM ever in use at once  */
    uint64_t largest_free;      /* the biggest run of free pages: the largest
                                 * block that could be given out in one piece
                                 * (small next to `available` = fragmented)  */
    uint64_t programs;          /* private memory of every program (code,
                                 * stack, heap) that has RAM behind it       */
    uint64_t shared;            /* shared memory objects (window pictures...) */
    uint64_t file_cache;        /* the block cache: recently used disk data  */
    uint64_t file_cache_dirty;  /* ...of which changed, not yet on the disk  */
    uint64_t kernel_heap;       /* pages the kernel's heap (kmalloc) holds   */
    uint64_t kernel_heap_used;  /* ...of which in objects right now          */
    uint64_t page_tables;       /* the page tables of every address space    */
    uint64_t failed_allocations;/* page and heap requests refused since boot */
    /* Since K94 (0 from an older kernel): */
    uint64_t promised;          /* memory programs have asked for but not
                                 * touched yet: no RAM behind it, but kept
                                 * free for them (mm/user_memory.h)          */
    uint64_t page_cache;        /* pages of files kept in RAM for mapping and
                                 * futexes (mm/page_cache.h); part of "used" */
    uint64_t reserved[4];       /* 0                                         */
};
_Static_assert(sizeof(struct memory_stats) == 160, "struct memory_stats is ABI");

/* STATS_SCHED: the scheduler's counters (they only grow: a rate needs two
 * samples, like SYS_CPU_STATS). */
struct sched_summary {
    uint64_t context_switches;  /* thread switches since boot, all processors */
    uint64_t threads;           /* every thread: programs' and the kernel's   */
    uint64_t ipis;              /* messages between processors, since boot    */
    uint64_t tlb_shootdowns;    /* "forget this mapping" requests served      */
    uint32_t cpus;              /* processors scheduling threads              */
    uint32_t timer_hz;          /* scheduler ticks per second                 */
    uint64_t reserved[4];       /* 0                                          */
};
_Static_assert(sizeof(struct sched_summary) == 72, "struct sched_summary is ABI");

/* STATS_PROCESS: one program in detail (SYS_PROCESS_LIST has the numbers
 * that change every second; these mostly never change). */
#define PROCESS_DETAIL_TEXT_MAX     256     /* each text, with its '\0'       */

#define PROCESS_DETAIL_FINISHED     (1u << 0)   /* ended, not yet collected    */
#define PROCESS_DETAIL_SYSTEM       (1u << 1)   /* loaded from /bin            */
#define PROCESS_DETAIL_TERMINAL     (1u << 2)   /* runs in a terminal window   */
#define PROCESS_DETAIL_CWD_HIDDEN   (1u << 3)   /* another account's: no cwd   */
#define PROCESS_DETAIL_CUT          (1u << 4)   /* command line cut to fit     */
#define PROCESS_DETAIL_IO_HIDDEN    (1u << 5)   /* another account's: no I/O   */

struct process_details {
    int64_t  pid;
    int64_t  parent_pid;                /* 0: started by the kernel         */
    char     path[PROCESS_DETAIL_TEXT_MAX];         /* "/bin/spin"           */
    char     command_line[PROCESS_DETAIL_TEXT_MAX]; /* "spin busy"           */
    char     cwd[PROCESS_DETAIL_TEXT_MAX];          /* working directory     */
    uint64_t private_bytes;             /* = process_entry.memory_bytes     */
    uint64_t shared_bytes;              /* shared memory it has mapped      */
    uint64_t regions;                   /* separate pieces of its memory    */
    uint32_t uid, gid;                  /* the account it runs as           */
    uint32_t flags;                     /* PROCESS_DETAIL_*                 */
    uint32_t children;                  /* programs it started, not collected */
    int64_t  ended_by;                  /* who ended it (0: nobody)         */
    /* K14: bytes through its file and socket calls since it started
     * (SYS_FILE_READ/WRITE on files - not pipes - and SOCKET_SEND/RECV).
     * Only its own account (or root) is told; else 0 and IO_HIDDEN. */
    uint64_t file_read_bytes;
    uint64_t file_written_bytes;
    uint64_t net_received_bytes;
    uint64_t net_sent_bytes;
};
_Static_assert(sizeof(struct process_details) == 864, "struct process_details is ABI");

/*
 * STATS_THREADS (K145): the kernel's own threads, one entry each - the
 * work no program's line in SYS_PROCESS_LIST accounts for (drivers, the
 * file system's writer, the network's...). Not the processors' idle
 * threads, not programs' threads. Up to `max` entries are copied, in the
 * order the threads were made; the return value is how many there are
 * (more than max: call again with a bigger buffer; max 0 just counts).
 * CPU time only grows, so a rate needs two samples, as for programs; an
 * id is never reused while the machine runs.
 */
#define KERNEL_THREAD_NAME_MAX  32          /* with its '\0'                  */
#define KERNEL_THREADS_MAX      512         /* the most one call copies       */

#define KERNEL_THREAD_READY     0u          /* waits for its turn on a CPU    */
#define KERNEL_THREAD_RUNNING   1u          /* on a CPU right now             */
#define KERNEL_THREAD_WAITING   2u          /* waits for an event or a time   */

#define KERNEL_THREAD_IDLE_WAIT (1u << 0)   /* waits for work (not hung)      */
#define KERNEL_THREAD_COARSE    (1u << 1)   /* cpu_ns rounded down to 100 ms:
                                             * the caller is not root         */

struct kernel_thread_entry {
    uint64_t id;                            /* the thread's number            */
    char     name[KERNEL_THREAD_NAME_MAX];  /* "blkflush", '\0'-terminated    */
    uint64_t cpu_ns;                        /* CPU time used since it started */
    int32_t  cpu;                           /* RUNNING: on which; else -1     */
    uint8_t  state;                         /* KERNEL_THREAD_READY ...        */
    uint8_t  flags;                         /* KERNEL_THREAD_*                */
    uint16_t reserved;                      /* 0                              */
};
_Static_assert(sizeof(struct kernel_thread_entry) == 56, "struct kernel_thread_entry is ABI");

#endif
