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
 *   STATS_PROFILE   uint64_t seconds (1-60)    struct stats_profile *out  0
 *   STATS_MEMORY_MAP   struct stats_memory_map *out   0                 0
 *   STATS_MEMORY_CHECK struct stats_memory_check *out 0                 0
 *   STATS_MEMTEST      struct stats_memtest *io       0                 0
 *   STATS_REPORT       uint64_t which (STATS_REPORT_*) char *out (STATS_REPORT_MAX)  bytes
 *   STATS_ACPI_REPORT  const struct stats_acpi_request *  char *out     bytes
 *   STATS_COMPRESSED   struct stats_compressed *out   0                 0
 *   STATS_SUBJECT      int64_t pid                char out[STATS_SUBJECT_MAX]  0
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
 * STATS_PROFILE (root only, never an agent: -EPERM / -EACCES; G8d stage
 * 4, the kernel shell's `profile`): samples where the processors spend
 * their time for `seconds` (sched/profile.h), the caller waiting that
 * long, then the top kernel functions and programs. -EBUSY: another
 * profile runs.
 *
 * ROOT'S DIAGNOSTICS (G8d stage 4: the kernel shell's `mem map`, `mem
 * check`, `memtest`, `cpus tlb` and `cpus locks` as programs). Root only
 * (-EPERM), never an agent (-EACCES):
 *   STATS_MEMORY_MAP    the physical memory map the boot loader gave, and
 *                       the paging features (physical addresses: root's).
 *   STATS_MEMORY_CHECK  the page allocator's and the heap's own data walked
 *                       for damage (read-only).
 *   STATS_MEMTEST       ONE step of a memory test: the kernel takes up to
 *                       `mib` MiB of the free RAM it can spare (0: all it
 *                       can spare - the free RAM less an eighth of the RAM,
 *                       at least 64 MiB, kept for the system), writes
 *                       `pattern` (STATS_MEMTEST_*, with `seed`) into all of
 *                       it before reading any back (far more than the
 *                       caches hold, so the reads come from the RAM),
 *                       gives it back, and says what was wrong. The
 *                       program loops over patterns and passes, so nothing
 *                       is kept between calls. A signal stops a step
 *                       (-EINTR, the RAM given back); -ENOMEM too little to
 *                       spare. `memtest` (user/commands/memtest.c).
 *   STATS_REPORT        a developer's text report into `out` (at most
 *                       STATS_REPORT_MAX bytes, '\0'-ended; returns the
 *                       length): STATS_REPORT_TLB, the TLB invalidations
 *                       by cause and caller (PLAN.md K254);
 *                       STATS_REPORT_LOCKS, how often the locks were
 *                       contended (sync/sync_stats.h). Text, as the kernel
 *                       shell printed it: these are for reading by a
 *                       person while chasing a problem, and their layout
 *                       follows the kernel's counters, so no program
 *                       should parse them. -ERANGE: it was cut.
 *   STATS_ACPI_REPORT   root's `acpi` (drivers/acpi/acpi_report.h): what
 *                       the firmware's AML interpreter knows, as text for
 *                       a person - the summary, the namespace tree below a
 *                       path, the devices, one read-only method evaluated
 *                       (a fixed list: _STA _BST _BIF _BIX _PSR _LID _BCL
 *                       _BQC _TMP _HID _UID _ADR _CRS _STR _CRT), the
 *                       recent notifications, the backlight's ways. Into
 *                       `out` (request.size bytes, at most
 *                       STATS_ACPI_REPORT_MAX); returns the whole length:
 *                       -ERANGE when it did not fit (what fit is there,
 *                       '\0'-ended). Text, for the same reason as
 *                       STATS_REPORT. -ENOMEM: longer than the maximum.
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
#define STATS_PROFILE   4u
#define STATS_MEMORY_MAP    5u
#define STATS_MEMORY_CHECK  6u
#define STATS_MEMTEST       7u
#define STATS_REPORT        8u
#define STATS_ACPI_REPORT   9u
#define STATS_COMPRESSED    10u     /* added December 2026 (K851) */
#define STATS_SUBJECT       11u     /* added December 2026 (Settings >
                                       Notifications, per app) */

/*
 * STATS_SUBJECT: who a program is, as the kernel checked it at its start -
 * "app:NAME" (an installed app's own image, by the manifest the kernel
 * verified), "bin:NAME" (a program of the system's own in /bin), else
 * "path:/the/program" - the subject the microphone and the camera are
 * allowed by (security/device_access.h). The desktop names and switches a
 * notification's sender by it: a program can't pass for an installed app
 * by its file's name. Anyone may ask (a program's path is public in
 * STATS_PROCESS already); -ESRCH no such program, -ENAMETOOLONG a path
 * subject that doesn't fit, -EFAULT.
 */
#define STATS_SUBJECT_MAX   48      /* with its '\0' (DEVACCESS_SUBJECT_MAX) */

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
    /* Since K834 (0 from an older kernel): the background reclaim
     * (mm/reclaim.h) keeps `available` above `reclaim_low`, giving back
     * clean cache up to `reclaim_high`; what it gave back, and what was
     * given back inside allocations instead (a burst it couldn't keep up
     * with), since boot. */
    uint64_t reclaim_low;       /* bytes                                     */
    uint64_t reclaim_high;      /* bytes                                     */
    uint64_t reclaimed_background;  /* bytes                                 */
    uint64_t reclaimed_direct;  /* bytes                                     */
};
_Static_assert(sizeof(struct memory_stats) == 160, "struct memory_stats is ABI");

/*
 * STATS_COMPRESSED (K851, docs/COMPRESSED_MEMORY.md): compressed memory.
 * Cold program pages are kept LZ4-compressed in a pool in RAM until they
 * are touched. Byte counts; `pages_bytes` is what the stored pages were
 * (4 KiB each), `pool_bytes` the RAM they take now, so the saving is the
 * difference. `counted_bytes` is what compression adds to the memory
 * programs may still be promised: the pool, plus half the saving unless
 * `strict` (MEMORY_POLICY in abi/memory.h). One entry per program that
 * has compressed pages, up to STATS_COMPRESSED_PROCESSES (every program
 * fits: PROCESS_LIST_MAX). Anyone may read it, like SYS_PROCESS_LIST.
 */
#define STATS_COMPRESSED_PROCESSES 256
struct stats_compressed_process {
    int64_t  pid;
    uint64_t bytes;             /* its pages compressed now (4 KiB each)     */
};
struct stats_compressed {
    uint64_t pages_bytes;       /* program memory held compressed            */
    uint64_t stored_bytes;      /* ...compressed to this many bytes (root
                                 * only, else 0: it measures compressibility) */
    uint64_t pool_bytes;        /* RAM the pool takes for it                 */
    uint64_t zero_bytes;        /* of pages_bytes, all-zero pages (no pool)  */
    uint64_t counted_bytes;     /* added to what may still be promised       */
    uint64_t cap_bytes;         /* the pool's limit (a quarter of RAM)       */
    uint64_t stored_total;      /* pages compressed since boot               */
    uint64_t loaded_total;      /* pages brought back since boot             */
    uint64_t refused_total;     /* pages that didn't compress, since boot    */
    uint32_t strict;            /* 1: strict promises (nothing counted)      */
    uint32_t processes;         /* entries in process[]                      */
    uint64_t reserved[4];       /* 0                                         */
    struct stats_compressed_process process[STATS_COMPRESSED_PROCESSES];
};
_Static_assert(sizeof(struct stats_compressed) == 4208, "struct stats_compressed is ABI");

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
#define PROCESS_DETAIL_ROOT_TASK    (1u << 6)   /* K539: run as administrator  */
                                                /* by the root dialog, or one of
                                                 * its descendants (never dropped) */
#define PROCESS_DETAIL_AGENT        (1u << 7)   /* runs as an AI agent (docs/
                                                   AGENTS.md; December 2026:
                                                   the desktop types no key
                                                   for one)                    */

/* Bits 8-9: its memory band (MEMORY_BAND_* in abi/process.h; K835). */
#define PROCESS_DETAIL_BAND_SHIFT   8
#define PROCESS_DETAIL_BAND_MASK    (3u << PROCESS_DETAIL_BAND_SHIFT)
/* Another account's program (audit 7, K965): path and command_line are
 * left empty, as the cwd is (root and its own account see them). */
#define PROCESS_DETAIL_COMMAND_HIDDEN (1u << 10)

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

/* STATS_PROFILE */
#define STATS_PROFILE_SECONDS_MAX 60
#define STATS_PROFILE_TOP         16

struct stats_profile_entry {
    char     name[48];              /* a kernel function, or a program     */
    uint64_t samples;
};

struct stats_profile {
    uint64_t samples, idle, kernel, user, dropped;
    uint64_t ms;                    /* how long it ran                     */
    uint32_t cpus;                  /* processors that took samples        */
    uint32_t kernel_count;          /* kernel_top[0..kernel_count)         */
    uint32_t user_count;            /* user_top[0..user_count)             */
    uint32_t reserved;
    struct stats_profile_entry kernel_top[STATS_PROFILE_TOP];   /* most first */
    struct stats_profile_entry user_top[STATS_PROFILE_TOP];
};
_Static_assert(sizeof(struct stats_profile) == 64 + 2 * 16 * 56, "struct stats_profile is ABI");

/* STATS_MEMORY_MAP */
#define STATS_MAP_ENTRIES 256u

#define STATS_MAP_USABLE              0u    /* free RAM                       */
#define STATS_MAP_RESERVED            1u    /* firmware/devices               */
#define STATS_MAP_ACPI_RECLAIMABLE    2u
#define STATS_MAP_ACPI_NVS            3u
#define STATS_MAP_BAD                 4u    /* broken RAM                     */
#define STATS_MAP_BOOTLOADER          5u    /* the boot loader's, freed later */
#define STATS_MAP_KERNEL              6u
#define STATS_MAP_FRAMEBUFFER         7u
#define STATS_MAP_UNKNOWN             8u

struct stats_map_entry {
    uint64_t base, length;              /* physical, bytes                   */
    uint32_t type;                      /* STATS_MAP_*                       */
    char     type_name[28];             /* the kernel's word for it          */
};
_Static_assert(sizeof(struct stats_map_entry) == 48, "struct stats_map_entry is ABI");

#define STATS_PAGING_NX     (1u << 0)   /* no-execute protection             */
#define STATS_PAGING_PAT    (1u << 1)   /* own page attribute table          */
#define STATS_PAGING_GLOBAL (1u << 2)   /* global pages                      */

struct stats_memory_map {
    uint32_t count;                     /* entries in the map                */
    uint32_t shown;                     /* entries[0..shown)                 */
    uint64_t dropped;                   /* entries the boot ignored          */
    uint64_t lost_pages;                /* usable pages ignored              */
    uint32_t paging;                    /* STATS_PAGING_*                    */
    uint32_t reserved;
    uint64_t kva_used_pages, kva_total_pages, kva_allocations, kva_device_mappings;
    struct stats_map_entry entries[STATS_MAP_ENTRIES];
};
_Static_assert(sizeof(struct stats_memory_map) == 64 + 48 * STATS_MAP_ENTRIES,
               "struct stats_memory_map is ABI");

/* STATS_MEMORY_CHECK */
struct stats_memory_check {
    uint32_t pages_ok;                  /* 1: the page allocator is consistent */
    uint32_t heap_ok;                   /* 1: the kernel heap is consistent  */
    char     pages_problem[192];        /* "" when ok                        */
    char     heap_problem[192];
};
_Static_assert(sizeof(struct stats_memory_check) == 392, "struct stats_memory_check is ABI");

/* STATS_MEMTEST: `mib`, `pattern` and `seed` in; the rest out. */
#define STATS_MEMTEST_OWN_ADDRESS       0u
#define STATS_MEMTEST_CHECKER           1u
#define STATS_MEMTEST_CHECKER_INVERTED  2u
#define STATS_MEMTEST_WALKING_ONES      3u
#define STATS_MEMTEST_RANDOM            4u
#define STATS_MEMTEST_PATTERNS          5u
#define STATS_MEMTEST_BAD_MAX           16u

struct stats_memtest_bad {
    uint64_t phys;                      /* the first wrong word of its block */
    uint64_t expected, actual;
    uint64_t more;                      /* wrong words after it in the block */
};

struct stats_memtest {
    uint64_t mib;                       /* in: 0 = all it can spare           */
    uint32_t pattern;                   /* in: STATS_MEMTEST_*                */
    uint32_t reserved;                  /* in: 0                              */
    uint64_t seed;                      /* in: the random pattern's           */
    /* out */
    uint64_t tested_mib;                /* what it could take                 */
    uint64_t spare_mib, free_mib, kept_mib;   /* the limits it worked to      */
    uint64_t wrong;                     /* wrong words                        */
    uint64_t ms;                        /* how long the step took             */
    uint32_t bad_count;                 /* bad[0..bad_count)                  */
    uint32_t reserved2;
    struct stats_memtest_bad bad[STATS_MEMTEST_BAD_MAX];
};
_Static_assert(sizeof(struct stats_memtest) == 80 + 32 * STATS_MEMTEST_BAD_MAX,
               "struct stats_memtest is ABI");

/* STATS_REPORT */
#define STATS_REPORT_TLB    0u
#define STATS_REPORT_LOCKS  1u
#define STATS_REPORT_MAX    16384u

/* STATS_ACPI_REPORT */
#define STATS_ACPI_SUMMARY    0u
#define STATS_ACPI_TREE       1u        /* path: "" the whole namespace   */
#define STATS_ACPI_DEVICES    2u
#define STATS_ACPI_EVAL       3u        /* path: the method               */
#define STATS_ACPI_EVENTS     4u
#define STATS_ACPI_BACKLIGHT  5u
#define STATS_ACPI_REPORT_MAX (8u << 20)
#define STATS_ACPI_PATH_MAX   208u

struct stats_acpi_request {
    uint32_t part;                      /* STATS_ACPI_*                    */
    uint32_t reserved;                  /* 0                               */
    uint64_t size;                      /* bytes at `out`                  */
    char     path[STATS_ACPI_PATH_MAX]; /* TREE and EVAL; "" otherwise     */
};
_Static_assert(sizeof(struct stats_acpi_request) == 224, "struct stats_acpi_request is ABI");

/* Sizes fixed (K889: these had no size check; a field added or a
 * padding change must be a deliberate interface change). */
_Static_assert(sizeof(struct stats_compressed_process) == 16, "ABI");
_Static_assert(sizeof(struct stats_memtest_bad) == 32, "ABI");
_Static_assert(sizeof(struct stats_profile_entry) == 56, "ABI");

#endif
