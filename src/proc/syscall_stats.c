/*
 * syscall_stats.c - SYS_STATS: read-only numbers for a task manager
 * (abi/stats.h explains each one).
 *
 * Nothing here keeps numbers of its own: each part of the kernel already
 * counts what it owns, under its own lock, and this file only asks them
 * one after the other and copies the answers out:
 *
 *   the page allocator   mm/pmm.c       managed, free, largest free run
 *   the memory map       mm/mem_stats.c reported RAM, what is not managed
 *   the kernel heap      mm/kheap.c     its pages, and how much is in use
 *   the page tables      mm/vmm.c       table pages of every address space
 *   shared memory        proc/shm.c     pages of all shm objects
 *   the block cache      block/block.c  cached disk blocks, dirty ones
 *   the processes        proc/process.c their private memory, details
 *   the scheduler        sched/sched.c  context switches, threads, IPIs,
 *                                       the kernel's own threads (K145)
 *
 * Every call only reads; every pointer from the program is checked by
 * copy_to_user (proc/uaccess.h), after the answer is complete in kernel
 * memory - no lock is ever held while user memory is touched.
 */
#include "proc/syscall_stats.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/shm.h"
#include "proc/uaccess.h"
#include "block/block.h"
#include "mm/mem_stats.h"
#include "mm/pmm.h"
#include "mm/reclaim.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "mm/user_memory.h"
#include "mm/page_cache.h"
#include "sched/thread.h"
#include "sched/profile.h"
#include "arch/x86_64/percpu.h"   /* MAX_CPUS */
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/format.h"
#include "mm/memtest.h"
#include "drivers/acpi/acpi_report.h"
#include "boot/boot_info.h"
#include "arch/x86_64/tlb_stats.h"
#include "sync/sync_stats.h"
#include "sync/mutex.h"
#include "proc/signal.h"
#include "mm/compressed.h"
#include "security/device_access.h"
#include <stdarg.h>

/*
 * The largest free run, for STATS_MEMORY: a scan of the whole page bitmap
 * with interrupts off, and any program may ask. Kept for 250 ms (audit
 * MM-8): Task Manager and System Monitor ask once a second; a program
 * asking in a loop gets the kept answer instead of one scan per call.
 */
#define LARGEST_RUN_KEEP_MS 250

static uint64_t largest_free_run_kept(void)
{
    static uint64_t kept_pages, kept_at_ms;       /* 0: never measured */
    uint64_t now = timer_uptime_ms();
    uint64_t at = __atomic_load_n(&kept_at_ms, __ATOMIC_ACQUIRE);
    if (at != 0 && now - at < LARGEST_RUN_KEEP_MS)
        return __atomic_load_n(&kept_pages, __ATOMIC_RELAXED);
    uint64_t pages = pmm_largest_free_run();
    __atomic_store_n(&kept_pages, pages, __ATOMIC_RELAXED);
    __atomic_store_n(&kept_at_ms, now != 0 ? now : 1, __ATOMIC_RELEASE);
    return pages;
}

void stats_memory(struct memory_stats *out)
{
    memset(out, 0, sizeof *out);
    struct mem_summary summary;
    mem_stats_summary(&summary);
    struct kheap_stats heap;
    kheap_get_stats(&heap);
    struct vmm_stats vmm;
    vmm_get_stats(&vmm);
    struct block_cache_stats cache;
    block_cache_stats(&cache);

    out->reported = summary.ram_reported;
    out->managed = summary.ram_managed;
    out->available = summary.ram_available;
    out->not_managed = summary.ram_reported > summary.ram_managed
                     ? summary.ram_reported - summary.ram_managed : 0;
    out->peak_used = summary.ram_peak_used;
    out->largest_free = largest_free_run_kept() * PAGE_SIZE;
    if (out->largest_free > out->available)     /* kept from a moment ago */
        out->largest_free = out->available;
    out->programs = (uint64_t)process_private_pages_total() * PAGE_SIZE;
    out->shared = (uint64_t)shm_resident_pages() * PAGE_SIZE;   /* in RAM */
    /* Each cached block is one page of disk data (its small descriptor
     * is a heap object, counted with the heap). */
    out->file_cache = cache.blocks * PAGE_SIZE;
    out->file_cache_dirty = cache.dirty * PAGE_SIZE;
    out->kernel_heap = (heap.slab_pages + heap.large_pages + heap.large_kept_pages +
                        heap.registry_pages) * PAGE_SIZE;
    out->kernel_heap_used = heap.live_bytes;
    out->page_tables = vmm.table_pages * PAGE_SIZE;
    out->failed_allocations = summary.failed_allocations;
    out->promised = user_memory_promised_pages() * PAGE_SIZE;
    out->page_cache = (uint64_t)page_cache_pages() * PAGE_SIZE;
    struct reclaim_stats reclaim;
    reclaim_get_stats(&reclaim);
    out->reclaim_low = reclaim.low_mark * PAGE_SIZE;
    out->reclaim_high = reclaim.high_mark * PAGE_SIZE;
    out->reclaimed_background = reclaim.background_pages * PAGE_SIZE;
    out->reclaimed_direct = reclaim.direct_pages * PAGE_SIZE;
}

static int64_t stats_sched(uint64_t a)
{
    struct sched_summary out;
    memset(&out, 0, sizeof out);
    struct sched_stats stats;
    sched_get_stats(&stats);
    out.context_switches = stats.context_switches;
    out.threads = stats.threads;
    out.cpus = stats.cpus;
    out.timer_hz = TIMER_HZ;
    /* The per-processor counters, summed. Up to MAX_CPUS descriptions do
     * not belong on a 16 KiB kernel stack. */
    struct cpu_sched_info *info = kmalloc(MAX_CPUS * sizeof *info);
    if (info == NULL)
        return -ENOMEM;
    size_t count = sched_cpu_snapshot(info, MAX_CPUS);
    for (size_t i = 0; i < count; i++) {
        out.ipis += info[i].ipis;
        out.tlb_shootdowns += info[i].shootdowns;
    }
    kfree(info);
    return copy_to_user((void *)a, &out, sizeof out) < 0 ? -EFAULT : 0;
}

static int64_t stats_process(uint64_t pid, uint64_t b)
{
    if (!user_range_ok(b, sizeof(struct process_details)))
        return -EFAULT;                 /* before any work */
    struct process_details *details = kmalloc(sizeof *details);
    if (details == NULL)
        return -ENOMEM;
    struct cred me = process_cred(process_current());
    int err = process_get_details((int64_t)pid, &me, details);
    if (err == 0 && copy_to_user((void *)b, details, sizeof *details) < 0)
        err = -EFAULT;
    kfree(details);
    return err;
}

/* STATS_SUBJECT (abi/stats.h): the checked subject of a program. */
static int64_t stats_subject(uint64_t pid, uint64_t out_address)
{
    _Static_assert(STATS_SUBJECT_MAX == DEVACCESS_SUBJECT_MAX, "one subject size");
    if (!user_range_ok(out_address, STATS_SUBJECT_MAX))
        return -EFAULT;
    if ((int64_t)pid <= 0)
        return -ESRCH;
    struct process *p = process_find((int64_t)pid);
    if (p == NULL)
        return -ESRCH;
    char subject[DEVACCESS_SUBJECT_MAX];
    int err = devaccess_subject_of(p, subject);   /* path and net_app never change */
    struct cred me = process_cred(process_current()), them = process_cred(p);
    process_put(p);
    if (err < 0)
        return err;
    /* "app:NAME" and "bin:NAME" say no more than the program's name in
     * PROCESS_LIST; a "path:/..." of another account's program is its
     * path, hidden as in STATS_PROCESS (audit 7, K965). */
    if (me.uid != UID_ROOT && me.uid != them.uid && strncmp(subject, "path:", 5) == 0)
        return -EPERM;
    char out[STATS_SUBJECT_MAX];
    memset(out, 0, sizeof out);           /* no stale kernel bytes after the '\0' */
    strlcpy(out, subject, sizeof out);
    return copy_to_user((void *)out_address, out, sizeof out) < 0 ? -EFAULT : 0;
}

#define COARSE_NS   (100ull * 1000 * 1000)  /* KERNEL_THREAD_COARSE: 100 ms */

size_t stats_kernel_threads(struct kernel_thread_entry *out, size_t max, bool root)
{
    if (max > KERNEL_THREADS_MAX)
        max = KERNEL_THREADS_MAX;
    /* The scheduler's snapshot first (its lock held only for the copy),
     * then the ABI's entries: nothing is translated under the lock. */
    struct kernel_thread_info *info = max > 0 ? kmalloc(max * sizeof *info) : NULL;
    if (max > 0 && info == NULL)
        return 0;
    size_t total = 0;
    size_t n = thread_kernel_snapshot(info, max, &total);
    for (size_t i = 0; i < n; i++) {
        struct kernel_thread_entry *e = &out[i];
        memset(e, 0, sizeof *e);
        e->id = info[i].id;
        memcpy(e->name, info[i].name, sizeof e->name);
        e->name[sizeof e->name - 1] = '\0';
        e->cpu_ns = root ? info[i].cpu_ns : info[i].cpu_ns / COARSE_NS * COARSE_NS;
        e->cpu = info[i].cpu;
        e->state = info[i].state == THREAD_RUNNING ? KERNEL_THREAD_RUNNING
                 : info[i].state == THREAD_READY ? KERNEL_THREAD_READY : KERNEL_THREAD_WAITING;
        e->flags = (info[i].idle_wait ? KERNEL_THREAD_IDLE_WAIT : 0) |
                   (root ? 0 : KERNEL_THREAD_COARSE);
    }
    kfree(info);
    return total;
}

static int64_t stats_threads(uint64_t user_out, uint64_t max)
{
    if (max > KERNEL_THREADS_MAX)
        max = KERNEL_THREADS_MAX;
    if (max > 0 && !user_range_ok(user_out, max * sizeof(struct kernel_thread_entry)))
        return -EFAULT;                 /* before any work */
    struct kernel_thread_entry *entries = NULL;
    if (max > 0 && (entries = kmalloc(max * sizeof *entries)) == NULL)
        return -ENOMEM;
    struct cred me = process_cred(process_current());
    size_t total = stats_kernel_threads(entries, max, cred_is_root(&me));
    size_t copied = total < max ? total : max;
    int64_t result = (int64_t)total;
    if (copied > 0 && copy_to_user((void *)user_out, entries, copied * sizeof *entries) < 0)
        result = -EFAULT;
    kfree(entries);
    return result;
}

_Static_assert(STATS_PROFILE_TOP == PROFILE_TOP && STATS_PROFILE_SECONDS_MAX == PROFILE_SECONDS_MAX,
               "abi/stats.h: the profile's sizes");
_Static_assert(sizeof(((struct stats_profile_entry *)0)->name) ==
               sizeof(((struct profile_entry *)0)->name), "abi/stats.h: a profile name");

/* STATS_PROFILE: root's `profile` (G8d stage 4). */
static int64_t stats_profile(uint64_t seconds, uint64_t user_out)
{
    struct cred me = process_cred(process_current());
    if (me.agent != 0)
        return -EACCES;
    if (!cred_is_root(&me))
        return -EPERM;
    if (seconds == 0 || seconds > PROFILE_SECONDS_MAX)
        return -EINVAL;
    if (!user_range_ok(user_out, sizeof(struct stats_profile)))
        return -EFAULT;
    struct profile_result *r = kmalloc(sizeof *r);
    struct stats_profile *out = kzalloc(sizeof *out);
    int64_t err = r == NULL || out == NULL ? -ENOMEM : profile_run(seconds * 1000, r);
    if (err == 0) {
        out->samples = r->samples;
        out->idle = r->idle;
        out->kernel = r->kernel;
        out->user = r->user;
        out->dropped = r->dropped;
        out->ms = r->ms;
        out->cpus = r->cpus;
        out->kernel_count = (uint32_t)(r->kernel_count < PROFILE_TOP ? r->kernel_count
                                                                     : PROFILE_TOP);
        out->user_count = (uint32_t)(r->user_count < PROFILE_TOP ? r->user_count : PROFILE_TOP);
        for (uint32_t i = 0; i < out->kernel_count; i++) {
            strlcpy(out->kernel_top[i].name, r->kernel_top[i].name, sizeof out->kernel_top[i].name);
            out->kernel_top[i].samples = r->kernel_top[i].samples;
        }
        for (uint32_t i = 0; i < out->user_count; i++) {
            strlcpy(out->user_top[i].name, r->user_top[i].name, sizeof out->user_top[i].name);
            out->user_top[i].samples = r->user_top[i].samples;
        }
        if (copy_to_user((void *)user_out, out, sizeof *out) < 0)
            err = -EFAULT;
    }
    kfree(r);
    kfree(out);
    return err;
}

/* ------------------------------------------ root's diagnostics (G8d) -- */

/* abi/stats.h, ROOT'S DIAGNOSTICS: root only, never an agent. */
static int64_t diagnostics_allowed(void)
{
    struct cred me = process_cred(process_current());
    if (me.agent != 0)
        return -EACCES;
    return cred_is_root(&me) ? 0 : -EPERM;
}

_Static_assert(BOOT_MEMORY_USABLE == STATS_MAP_USABLE && BOOT_MEMORY_RESERVED == STATS_MAP_RESERVED &&
               BOOT_MEMORY_ACPI_RECLAIMABLE == STATS_MAP_ACPI_RECLAIMABLE &&
               BOOT_MEMORY_ACPI_NVS == STATS_MAP_ACPI_NVS && BOOT_MEMORY_BAD == STATS_MAP_BAD &&
               BOOT_MEMORY_BOOTLOADER_RECLAIMABLE == STATS_MAP_BOOTLOADER &&
               BOOT_MEMORY_KERNEL == STATS_MAP_KERNEL &&
               BOOT_MEMORY_FRAMEBUFFER == STATS_MAP_FRAMEBUFFER &&
               BOOT_MEMORY_UNKNOWN == STATS_MAP_UNKNOWN, "abi/stats.h: the map's types");

/* STATS_MEMORY_MAP: `mem map`. The boot's map never changes after the
 * boot, so it is read without a lock. */
static int64_t stats_memory_map(uint64_t user_out)
{
    int64_t err = diagnostics_allowed();
    if (err < 0)
        return err;
    if (!user_range_ok(user_out, sizeof(struct stats_memory_map)))
        return -EFAULT;
    struct stats_memory_map *m = kzalloc(sizeof *m);
    if (m == NULL)
        return -ENOMEM;
    const struct boot_info *boot = boot_info();
    m->count = (uint32_t)boot->memory_count;
    m->shown = m->count < STATS_MAP_ENTRIES ? m->count : STATS_MAP_ENTRIES;
    for (uint32_t i = 0; i < m->shown; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        m->entries[i].base = r->base;
        m->entries[i].length = r->length;
        m->entries[i].type = (uint32_t)r->type <= STATS_MAP_UNKNOWN ? (uint32_t)r->type
                                                                    : STATS_MAP_UNKNOWN;
        strlcpy(m->entries[i].type_name, boot_memory_type_name(r->type),
                sizeof m->entries[i].type_name);
    }
    m->dropped = boot->memory_dropped;
    struct pmm_stats p;
    pmm_get_stats(&p);
    m->lost_pages = p.lost_pages;
    struct vmm_stats v;
    vmm_get_stats(&v);
    m->paging = (v.nx_supported ? STATS_PAGING_NX : 0) | (v.pat_supported ? STATS_PAGING_PAT : 0) |
                (v.global_pages ? STATS_PAGING_GLOBAL : 0);
    m->kva_used_pages = v.kva_used_pages;
    m->kva_total_pages = v.kva_total_pages;
    m->kva_allocations = v.kva_allocations;
    m->kva_device_mappings = v.kva_device_mappings;
    err = copy_to_user((void *)user_out, m, sizeof *m) < 0 ? -EFAULT : 0;
    kfree(m);
    return err;
}

/* STATS_MEMORY_CHECK: `mem check`. Walks the allocators' own data: every
 * bitmap, free list, poison byte and counter. Read-only. */
static int64_t stats_memory_check(uint64_t user_out)
{
    int64_t err = diagnostics_allowed();
    if (err < 0)
        return err;
    if (!user_range_ok(user_out, sizeof(struct stats_memory_check)))
        return -EFAULT;
    struct stats_memory_check *c = kzalloc(sizeof *c);
    if (c == NULL)
        return -ENOMEM;
    c->pages_ok = pmm_check_consistency(c->pages_problem, sizeof c->pages_problem) ? 1 : 0;
    c->heap_ok = kheap_check_consistency(c->heap_problem, sizeof c->heap_problem) ? 1 : 0;
    if (c->pages_ok)
        c->pages_problem[0] = '\0';
    if (c->heap_ok)
        c->heap_problem[0] = '\0';
    err = copy_to_user((void *)user_out, c, sizeof *c) < 0 ? -EFAULT : 0;
    kfree(c);
    return err;
}

/* A signal (Ctrl+C at the terminal) ends a memory-test step early. */
static bool memtest_stop(void)
{
    return signal_pending_current() != 0;
}

/* STATS_MEMTEST: one step of `memtest` (mm/memtest.h). One at a time:
 * two at once would only fight over the same spare RAM. */
static int64_t stats_memtest(uint64_t user_io)
{
    static struct mutex memtest_mutex = MUTEX_INIT(memtest_mutex, "memtest step");
    int64_t err = diagnostics_allowed();
    if (err < 0)
        return err;
    struct stats_memtest *io = kzalloc(sizeof *io);
    if (io == NULL)
        return -ENOMEM;
    if (copy_from_user(io, (const void *)user_io, sizeof *io) < 0) {
        kfree(io);
        return -EFAULT;
    }
    if (!mutex_trylock(&memtest_mutex)) {
        kfree(io);
        return -EBUSY;
    }
    err = memtest_step(io, memtest_stop);
    mutex_unlock(&memtest_mutex);
    /* The counts are worth having after a stop too. */
    if ((err == 0 || err == -EINTR) && copy_to_user((void *)user_io, io, sizeof *io) < 0)
        err = -EFAULT;
    kfree(io);
    return err;
}

/* STATS_REPORT: the kernel's own text reports, collected into a buffer
 * (their print functions take a printf-like function and no context, so
 * the collector is one static buffer, one report at a time). */
static struct mutex report_mutex = MUTEX_INIT(report_mutex, "stats report");
static char  *report_text;
static size_t report_length;
static bool   report_cut;

static void report_print(const char *format, ...)
{
    if (report_cut)
        return;
    va_list args;
    va_start(args, format);
    size_t room = STATS_REPORT_MAX - report_length;
    size_t wanted = kvsnprintf(report_text + report_length, room, format, args);
    va_end(args);
    if (wanted >= room) {
        report_length = STATS_REPORT_MAX - 1;
        report_cut = true;
    } else {
        report_length += wanted;
    }
}

static int64_t stats_report(uint64_t which, uint64_t user_out)
{
    int64_t err = diagnostics_allowed();
    if (err < 0)
        return err;
    if (which != STATS_REPORT_TLB && which != STATS_REPORT_LOCKS)
        return -EINVAL;
    if (!user_range_ok(user_out, STATS_REPORT_MAX))
        return -EFAULT;
    char *text = kzalloc(STATS_REPORT_MAX);
    if (text == NULL)
        return -ENOMEM;
    mutex_lock(&report_mutex);
    report_text = text;
    report_length = 0;
    report_cut = false;
    if (which == STATS_REPORT_TLB)
        tlb_stats_print(report_print);
    else
        sync_stats_print(report_print, NULL);
    size_t length = report_length;
    bool cut = report_cut;
    report_text = NULL;
    mutex_unlock(&report_mutex);
    text[length] = '\0';
    err = copy_to_user((void *)user_out, text, length + 1) < 0 ? -EFAULT
        : cut ? -ERANGE : (int64_t)length;
    kfree(text);
    return err;
}

/* STATS_ACPI_REPORT: root's `acpi`. */
static int64_t stats_acpi_report(uint64_t user_request, uint64_t user_out)
{
    int64_t err = diagnostics_allowed();
    if (err < 0)
        return err;
    struct stats_acpi_request req;
    if (copy_from_user(&req, (const void *)user_request, sizeof req) < 0)
        return -EFAULT;
    if (req.reserved != 0 || req.part > STATS_ACPI_BACKLIGHT || req.size == 0 ||
        req.size > STATS_ACPI_REPORT_MAX ||
        memchr(req.path, '\0', sizeof req.path) == NULL)
        return -EINVAL;
    bool takes_path = req.part == STATS_ACPI_TREE || req.part == STATS_ACPI_EVAL;
    if (!takes_path && req.path[0] != '\0')
        return -EINVAL;
    if (!user_range_ok(user_out, req.size))
        return -EFAULT;
    char *text;
    size_t length;
    err = acpi_report((enum acpi_report_part)req.part, takes_path ? req.path : NULL, &text,
                      &length);
    if (err < 0)
        return err;
    size_t fits = length < req.size ? length : (size_t)req.size - 1;
    char saved = text[fits];
    text[fits] = '\0';
    err = copy_to_user((void *)user_out, text, fits + 1) < 0 ? -EFAULT
        : fits < length ? -ERANGE : (int64_t)length;
    text[fits] = saved;
    kfree(text);
    return err;
}

/* K851: compressed memory, the whole machine and each program. */
static int64_t stats_compressed(uint64_t out_address)
{
    struct stats_compressed *out = kzalloc(sizeof *out);
    if (out == NULL)
        return -ENOMEM;
    struct compressed_stats st;
    compressed_get_stats(&st);
    out->pages_bytes = st.pages * PAGE_SIZE;
    /* The exact compressed size tells how compressible memory is: root
     * only (review K851-3); others see 0. */
    struct cred who = process_cred(process_current());
    out->stored_bytes = cred_is_root(&who) && who.agent == 0 ? st.bytes : 0;
    out->pool_bytes = st.pool_pages * PAGE_SIZE;
    out->zero_bytes = st.zero_pages * PAGE_SIZE;
    out->counted_bytes = st.counted * PAGE_SIZE;
    out->cap_bytes = st.cap_pages * PAGE_SIZE;
    out->stored_total = st.stored_total;
    out->loaded_total = st.loaded_total;
    out->refused_total = st.refused_total;
    out->strict = st.strict ? 1 : 0;
    out->processes = (uint32_t)process_compressed_list(out->process, STATS_COMPRESSED_PROCESSES);
    int64_t result = copy_to_user((void *)out_address, out, sizeof *out) < 0 ? -EFAULT : 0;
    kfree(out);
    return result;
}

int64_t sys_stats(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5)
{
    if (a4 != 0 || a5 != 0)
        return -EINVAL;
    switch (op) {
    case STATS_MEMORY: {
        if (b != 0)
            return -EINVAL;
        struct memory_stats out;
        stats_memory(&out);
        return copy_to_user((void *)a, &out, sizeof out) < 0 ? -EFAULT : 0;
    }
    case STATS_SCHED:
        if (b != 0)
            return -EINVAL;
        return stats_sched(a);
    case STATS_PROCESS:
        return stats_process(a, b);
    case STATS_THREADS:
        return stats_threads(a, b);
    case STATS_PROFILE:
        return stats_profile(a, b);
    case STATS_MEMORY_MAP:
        return b != 0 ? -EINVAL : stats_memory_map(a);
    case STATS_MEMORY_CHECK:
        return b != 0 ? -EINVAL : stats_memory_check(a);
    case STATS_MEMTEST:
        return b != 0 ? -EINVAL : stats_memtest(a);
    case STATS_REPORT:
        return stats_report(a, b);
    case STATS_ACPI_REPORT:
        return stats_acpi_report(a, b);
    case STATS_COMPRESSED:
        return b != 0 ? -EINVAL : stats_compressed(a);
    case STATS_SUBJECT:
        return stats_subject(a, b);
    default:
        return -EINVAL;
    }
}
