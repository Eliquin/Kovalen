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
#include "proc/shm.h"
#include "proc/uaccess.h"
#include "block/block.h"
#include "mm/mem_stats.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "mm/user_memory.h"
#include "mm/page_cache.h"
#include "sched/thread.h"
#include "arch/x86_64/percpu.h"   /* MAX_CPUS */
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/string.h"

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
    out->largest_free = pmm_largest_free_run() * PAGE_SIZE;
    out->programs = (uint64_t)process_private_pages_total() * PAGE_SIZE;
    out->shared = (uint64_t)shm_total_pages() * PAGE_SIZE;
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
    default:
        return -EINVAL;
    }
}
