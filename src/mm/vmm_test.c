/*
 * vmm_test.c - tests for the virtual memory manager.
 *
 * Several tests PROVE that protections work by attempting forbidden
 * accesses with the fault-safe probes (arch/x86_64/probe.asm): a write to
 * read-only memory must FAIL with -EFAULT, not silently succeed.
 */
#include <stdint.h>
#include "mm/vmm.h"
#include "boot/boot_info.h"
#include "mm/pmm.h"
#include "net/firewall.h"
#include "mm/memory.h"
#include "mm/fault.h"
#include "proc/uaccess.h"
#include "arch/x86_64/probe.h"
#include "arch/x86_64/user_mode.h"
#include "arch/x86_64/paging.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/tlb_stats.h"
#include "sched/preempt.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "test/ktest.h"

extern const char __kernel_start[], __kernel_text_start[], __kernel_rodata_start[], __kernel_data_start[];

/* Something writable in .data and something constant in .rodata. */
static volatile uint64_t test_data_word = 0x1234;
static const uint64_t test_rodata_word = 0x5678;

/* A lower-half address that nothing else uses (user space, Stage 4). */
#define TEST_LOWER_VA 0x0000100000000000ull

static uint64_t free_pages_now(void)
{
    struct pmm_stats stats;
    pmm_get_stats(&stats);
    return stats.free_pages;
}

/*
 * Touch the user half as the kernel space sees it. A kernel thread keeps
 * the page tables of whatever program ran last on its processor (lazy TLB,
 * sched.c), where TEST_LOWER_VA may be that program's memory - so load the
 * kernel's, and stay on this processor while the access runs.
 */
static int kernel_space_write(uint64_t value, bool user_window)
{
    uint64_t flags = irq_save();
    vmm_activate(NULL);
    if (user_window)
        user_access_begin();
    int err = probe_write_u64((void *)TEST_LOWER_VA, value);
    if (user_window)
        user_access_end();
    irq_restore(flags);
    return err;
}

static int kernel_space_read(uintptr_t va, uint64_t *value, bool user_window)
{
    uint64_t flags = irq_save();
    vmm_activate(NULL);
    if (user_window)
        user_access_begin();
    int err = probe_read_u64((void *)va, value);
    if (user_window)
        user_access_end();
    irq_restore(flags);
    return err;
}

KTEST(vmm_kernel_sections_have_exact_permissions)
{
    struct address_space *k = vmm_kernel_space();
    struct vmm_stats stats;
    vmm_get_stats(&stats);
    unsigned flags;

    /* Code: executable, not writable. */
    KCHECK(vmm_query(k, (uintptr_t)__kernel_text_start, NULL, &flags));
    KCHECK(flags & VMM_EXEC);
    KCHECK(!(flags & VMM_WRITE));

    /* Constants: neither writable nor executable. */
    KCHECK(vmm_query(k, (uintptr_t)&test_rodata_word, NULL, &flags));
    KCHECK(!(flags & VMM_WRITE));
    if (stats.nx_supported)
        KCHECK(!(flags & VMM_EXEC));

    /* Variables: writable, not executable. */
    KCHECK(vmm_query(k, (uintptr_t)&test_data_word, NULL, &flags));
    KCHECK(flags & VMM_WRITE);
    if (stats.nx_supported)
        KCHECK(!(flags & VMM_EXEC));
}

KTEST(vmm_read_only_memory_really_is_read_only)
{
    /* These rely on CR0.WP: without it, the kernel could write anyway. */
    uint64_t value;

    KCHECK_EQ(probe_read_u64(__kernel_text_start, &value), 0);
    KCHECK_EQ(probe_write_u64((void *)__kernel_text_start, value), -EFAULT);

    KCHECK_EQ(probe_read_u64(&test_rodata_word, &value), 0);
    KCHECK_EQ(value, 0x5678);
    KCHECK_EQ(probe_write_u64((void *)&test_rodata_word, 1), -EFAULT);
    KCHECK_EQ(test_rodata_word, 0x5678);

    /* ...while normal data is writable. */
    KCHECK_EQ(probe_write_u64((void *)&test_data_word, 0x9999), 0);
    KCHECK_EQ(test_data_word, 0x9999);
}

KTEST(vmm_unmapped_memory_faults_safely)
{
    uint64_t value;
    KCHECK_EQ(probe_read_u64((void *)0x10, &value), -EFAULT);           /* null page */
    KCHECK_EQ(kernel_space_read(TEST_LOWER_VA, &value, false), -EFAULT);  /* user half */
    /* A non-canonical address causes a general protection fault rather
     * than a page fault; the probe must handle that too. */
    KCHECK_EQ(probe_read_u64((void *)0x0000900000000000ull, &value), -EFAULT);
}

KTEST(vmm_direct_map_translates_correctly)
{
    phys_addr_t page = pmm_alloc_page();
    KCHECK(page != PHYS_NULL);

    phys_addr_t pa;
    unsigned flags;
    uint8_t *va = phys_to_virt(page);
    KCHECK(vmm_query(vmm_kernel_space(), (uintptr_t)va + 123, &pa, &flags));
    KCHECK_EQ(pa, page + 123);
    KCHECK(flags & VMM_WRITE);

    pmm_free_page(page);
}

KTEST(vmm_map_and_unmap_page)
{
    struct address_space *k = vmm_kernel_space();
    uint64_t before = free_pages_now();

    phys_addr_t page = pmm_alloc_page_zeroed();
    KCHECK(page != PHYS_NULL);

    /* Map the same physical page at a second address ("alias"). */
    KCHECK_EQ(vmm_map_page(k, TEST_LOWER_VA, page, VMM_WRITE | VMM_USER), 0);
    /* It's a USER page: with SMAP the kernel may only touch it inside an
     * explicit user_access_begin/end window. */
    if (cpu_has_smap())     /* outside the window: refused by the CPU */
        KCHECK_EQ(kernel_space_write(1, false), -EFAULT);
    int written = kernel_space_write(0xFEEDFACE, true);
    KCHECK_EQ(written, 0);
    KCHECK_EQ(*(uint64_t *)phys_to_virt(page), 0xFEEDFACE);   /* same RAM */

    /* Mapping the same address twice is refused. */
    KCHECK_EQ(vmm_map_page(k, TEST_LOWER_VA, page, VMM_WRITE | VMM_USER), -EEXIST);

    phys_addr_t old;
    KCHECK_EQ(vmm_unmap_page(k, TEST_LOWER_VA, &old), 0);
    KCHECK_EQ(old, page);
    uint64_t value;
    int read = kernel_space_read(TEST_LOWER_VA, &value, true);
    KCHECK_EQ(read, -EFAULT);
    KCHECK_EQ(vmm_unmap_page(k, TEST_LOWER_VA, NULL), -ENOENT);

    /* The page tables created for the alias were freed again: no leak. */
    pmm_free_page(page);
    KCHECK_EQ(free_pages_now(), before);
}

KTEST(vmm_rejects_invalid_requests)
{
    struct address_space *k = vmm_kernel_space();
    phys_addr_t page = 0x200000;
    KCHECK_EQ(vmm_map_page(k, TEST_LOWER_VA + 1, page, VMM_USER), -EINVAL);     /* unaligned va */
    KCHECK_EQ(vmm_map_page(k, TEST_LOWER_VA, page + 1, VMM_USER), -EINVAL);     /* unaligned pa */
    KCHECK_EQ(vmm_map_page(k, 0x0000900000000000ull, page, VMM_USER), -EINVAL); /* non-canonical */
    KCHECK_EQ(vmm_map_page(k, TEST_LOWER_VA, page, 0), -EINVAL);   /* kernel page in user half */
    KCHECK_EQ(vmm_map_page(k, 0xffffc00000000000ull, page, VMM_USER), -EINVAL); /* user page in kernel half */
    KCHECK_EQ(vmm_unmap_page(k, TEST_LOWER_VA + 8, NULL), -EINVAL);
}

KTEST(vmm_alloc_gives_zeroed_guarded_memory)
{
    uint64_t before = free_pages_now();

    uint8_t *mem = vmm_alloc(4, VMM_WRITE);
    KCHECK(mem != NULL);
    KCHECK(IS_ALIGNED((uintptr_t)mem, PAGE_SIZE));
    for (size_t i = 0; i < 4 * PAGE_SIZE; i++)
        KCHECK_EQ(mem[i], 0);
    memset(mem, 0x77, 4 * PAGE_SIZE);

    /* The page in front is a guard page: unmapped, and recognised. */
    uint8_t *guard = mem - PAGE_SIZE;
    uint64_t value;
    KCHECK_EQ(probe_read_u64(guard, &value), -EFAULT);
    KCHECK(vmm_is_guard_page((uintptr_t)guard));
    KCHECK(!vmm_is_guard_page((uintptr_t)mem));

    /* A second allocation sits after its own guard page, so overrunning the
     * first block faults too. */
    uint8_t *second = vmm_alloc(1, VMM_WRITE);
    KCHECK(second != NULL);
    KCHECK_EQ(probe_write_u64(mem + 4 * PAGE_SIZE, 1), -EFAULT);

    vmm_free(second, 1);
    /* Gone at once on the CPU that freed it (another CPU forgets it at
     * the batched flush, vmm.c "DEFERRED FREES"): stay on this one. */
    preempt_disable();
    vmm_free(mem, 4);
    int gone = probe_read_u64(mem, &value);
    preempt_enable();
    KCHECK_EQ(gone, -EFAULT);
    /* Its frames wait for the flush, but count as free already. */
    KCHECK_EQ(free_pages_now(), before);
}

KTEST(vmm_alloc_rejects_impossible_sizes)
{
    KCHECK(vmm_alloc(0, VMM_WRITE) == NULL);
    KCHECK(vmm_alloc((size_t)1 << 40, VMM_WRITE) == NULL);
    KCHECK(vmm_alloc(1, VMM_WRITE | VMM_USER) == NULL);
}

/* Kernel address space in live use: blocks, and pages apart from freed
 * blocks waiting for their batched flush ("DEFERRED FREES", vmm.c). The
 * flush may run at any moment - the page allocator asks for one before it
 * fails anyone, so draining memory runs it - and it lowers kva_used_pages
 * by the deferred pages without anything being freed then. */
struct kva_live {
    uint64_t pages;
    uint64_t blocks;
};

static struct kva_live kva_live_now(void)
{
    struct vmm_stats stats;
    vmm_get_stats(&stats);
    return (struct kva_live){ stats.kva_used_pages - stats.kva_deferred_pages,
                              stats.kva_allocations };
}

/* One try of vmm_alloc_rolls_back_when_memory_runs_out: use up almost all
 * RAM, keep 8 pages free, ask vmm_alloc for 64. Gives every page back
 * before returning. *live_same says whether the live address space was
 * the same before and after the failed call. */
static void alloc_with_memory_out(bool *failed, uint64_t *pages_kept, bool *live_same,
                                  uint64_t *free_before_out)
{
    /* (The page cache gives nothing back meanwhile: the counts are exact.) */
    pmm_shortage_handler saved = pmm_set_shortage_handler(NULL);
    uint64_t free_before = free_pages_now();

    phys_addr_t list = PHYS_NULL;
    while (free_pages_now() > 8) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = list;
        list = page;
    }
    uint64_t free_low = free_pages_now();

    struct kva_live before = kva_live_now();
    void *mem = vmm_alloc(64, VMM_WRITE);
    struct kva_live after = kva_live_now();
    uint64_t free_after_fail = free_pages_now();

    if (mem != NULL)
        vmm_free(mem, 64);
    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    pmm_set_shortage_handler(saved);

    *failed = mem == NULL;
    *pages_kept = free_low > free_after_fail ? free_low - free_after_fail : 0;
    *live_same = after.pages == before.pages && after.blocks == before.blocks;
    *free_before_out = free_before;
}

KTEST(vmm_alloc_rolls_back_when_memory_runs_out)
{
    /* vmm_alloc must fail AND give back the address space and pages it had
     * already taken. Its address space is measured as LIVE use, around the
     * call alone (K574: the whole-kernel counts before and after the drain
     * moved with the flush the drain itself runs, 138 pages after boot).
     * Another thread may still take or free a block during the call (a
     * thread's stack); a failed rollback would leave 65 pages and a block
     * taken on EVERY try, so up to 5 tries must give one exact match. */
    firewall_test_settle(5000);         /* no save of an earlier test's rule meanwhile */
    int tries = 0;
    bool exact = false;
    for (; tries < 5 && !exact; tries++) {
        bool failed, live_same;
        uint64_t pages_kept, free_before;
        alloc_with_memory_out(&failed, &pages_kept, &live_same, &free_before);
        KCHECK(failed);
        /* Allowed difference: page tables created on the way stay
         * allocated (kernel-half tables are kept), so at most a few pages. */
        KCHECK(pages_kept <= 2);
        KCHECK(free_pages_now() + 2 >= free_before);
        if (!failed)
            return;
        exact = live_same;
    }
    if (tries > 1)
        kprintf("(%d tries) ", tries);
    KCHECK(exact);
}

/* ---------------------------------------------------------------------
 * The rules from the independent review: W^X, frozen kernel layout,
 * all-or-nothing table creation, exact ownership of KVA blocks, address
 * space lifetime, page-size boundaries.
 * --------------------------------------------------------------------- */

/* Take pages from the allocator until only `keep` are free. Returns the
 * taken pages as a list threaded through the pages themselves. */
static pmm_shortage_handler drained_handler;

static phys_addr_t drain_until(uint64_t keep)
{
    /* While drained, the page cache gives the allocator nothing back
     * (pmm_set_shortage_handler): the counts here must stay exact. */
    drained_handler = pmm_set_shortage_handler(NULL);
    phys_addr_t list = PHYS_NULL;
    while (free_pages_now() > keep) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = list;
        list = page;
    }
    return list;
}

static void give_back(phys_addr_t list)
{
    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    pmm_set_shortage_handler(drained_handler);
}

KTEST(vmm_refuses_writable_executable_and_unknown_flags)
{
    struct address_space *k = vmm_kernel_space();
    phys_addr_t page = 0x200000;
    /* W^X, at every entry point. */
    KCHECK_EQ(vmm_map_page(k, TEST_LOWER_VA, page, VMM_USER | VMM_WRITE | VMM_EXEC), -EINVAL);
    KCHECK(vmm_alloc(1, VMM_WRITE | VMM_EXEC) == NULL);
    /* Flags nobody defined, and two cache types at once. */
    KCHECK_EQ(vmm_map_page(k, TEST_LOWER_VA, page, VMM_USER | (1u << 12)), -EINVAL);
    KCHECK_EQ(vmm_map_page(k, TEST_LOWER_VA, page,
                           VMM_USER | VMM_UNCACHED | VMM_WRITE_COMBINE), -EINVAL);
    KCHECK(vmm_alloc(1, VMM_WRITE | (1u << 30)) == NULL);
    /* vmm_alloc owns its pages: "shared" (not ours) makes no sense there. */
    KCHECK(vmm_alloc(1, VMM_WRITE | VMM_SHARED) == NULL);
    /* Audit MM-11: its RAM is in the direct map too, writable and write-
     * back - so never executable (a writable alias of code), uncached or
     * write-combining (two cache types for one page). Plain RAM works. */
    KCHECK(vmm_alloc(1, VMM_EXEC) == NULL);
    KCHECK(vmm_alloc(1, VMM_WRITE | VMM_UNCACHED) == NULL);
    KCHECK(vmm_alloc(1, VMM_WRITE | VMM_WRITE_COMBINE) == NULL);
    void *plain = vmm_alloc(1, VMM_WRITE);
    KCHECK(plain != NULL);
    vmm_free(plain, 1);
    /* ...and the kernel image is never mapped again: it has no writable
     * alias by design (not in the direct map). */
    const struct boot_info *boot = boot_info();
    KCHECK(vmm_map_physical(boot->kernel_physical_base, PAGE_SIZE, VMM_WRITE) == NULL);
    KCHECK(vmm_map_physical(boot->kernel_physical_base + 3 * PAGE_SIZE, 8, 0) == NULL);
    /* Device memory is never executable or for user mode. */
    KCHECK(vmm_map_physical(0xfee00000, 16, VMM_UNCACHED | VMM_EXEC) == NULL);
    KCHECK(vmm_map_physical(0xfee00000, 16, VMM_UNCACHED | VMM_USER) == NULL);
    /* No space at all. */
    KCHECK_EQ(vmm_map_page(NULL, TEST_LOWER_VA, page, VMM_USER), -EINVAL);
    KCHECK_EQ(vmm_unmap_page(NULL, TEST_LOWER_VA, NULL), -EINVAL);
    KCHECK(!vmm_query(NULL, TEST_LOWER_VA, NULL, NULL));
    vmm_space_destroy(NULL);                    /* allowed: does nothing */
    /* Nothing above created a mapping. */
    KCHECK(!vmm_query(k, TEST_LOWER_VA, NULL, NULL));
}

KTEST(vmm_kernel_layout_is_frozen_after_boot)
{
    struct address_space *k = vmm_kernel_space();
    uintptr_t text = (uintptr_t)__kernel_text_start;
    uintptr_t direct = (uintptr_t)phys_to_virt(0x100000);

    /* The kernel's code and the direct map can't be unmapped... */
    KCHECK_EQ(vmm_unmap_page(k, text, NULL), -EPERM);
    KCHECK_EQ(vmm_unmap_page(k, ALIGN_DOWN(direct, PAGE_SIZE), NULL), -EPERM);
    /* ...nor can anything new appear next to them. */
    KCHECK_EQ(vmm_map_page(k, ALIGN_DOWN((uintptr_t)__kernel_start, PAGE_SIZE) - PAGE_SIZE,
                           0x200000, 0), -EPERM);
    /* And it is all still there. */
    phys_addr_t pa;
    unsigned flags;
    KCHECK(vmm_query(k, text, &pa, &flags));
    KCHECK(flags & VMM_EXEC);
    KCHECK(!(flags & VMM_WRITE));
    KCHECK(vmm_query(k, direct, &pa, &flags));
    KCHECK_EQ(pa, 0x100000);

    /* A process's space reaches the same (shared) kernel tables, under
     * the kernel's rules. */
    struct address_space *space = vmm_space_create();
    KCHECK(space != NULL);
    KCHECK_EQ(vmm_unmap_page(space, text, NULL), -EPERM);
    KCHECK(vmm_query(space, direct, &pa, NULL));
    KCHECK_EQ(pa, 0x100000);
    vmm_space_destroy(space);
}

KTEST(vmm_mapping_out_of_memory_leaves_no_tables_behind)
{
    /* TEST_LOWER_VA's top-level slot is empty in the kernel space, so a
     * mapping there needs THREE new tables. With 0, 1 or 2 free pages it
     * must fail - and give back the tables it did manage to create. */
    struct address_space *k = vmm_kernel_space();
    KCHECK(!vmm_query(k, TEST_LOWER_VA, NULL, NULL));
    int exercised = 0;          /* rounds where the drain hit its target */
    for (uint64_t keep = 0; keep <= 3; keep++) {
        phys_addr_t taken = drain_until(keep);
        uint64_t before = free_pages_now();
        int err = vmm_map_page(k, TEST_LOWER_VA, 0x200000, VMM_USER);
        uint64_t after_map = free_pages_now();
        int unmapped = err == 0 ? vmm_unmap_page(k, TEST_LOWER_VA, NULL) : -ENOENT;
        uint64_t after_unmap = free_pages_now();
        give_back(taken);

        if (before == keep)
            exercised++;
        if (before == keep && keep < 3) {
            KCHECK_EQ(err, -ENOMEM);
            KCHECK_EQ(after_map, before);       /* every new table freed */
        } else if (before == 3) {
            KCHECK_EQ(err, 0);                  /* exactly enough       */
            KCHECK_EQ(after_map, 0);
            KCHECK_EQ(unmapped, 0);
            KCHECK_EQ(after_unmap, 3);          /* tables freed on unmap */
        }
    }
    KCHECK_EQ(exercised, 4);
    KCHECK(!vmm_query(k, TEST_LOWER_VA, NULL, NULL));
}

KTEST(vmm_blocks_are_freed_only_whole_and_by_their_kind)
{
    uint64_t before = free_pages_now();
    uint8_t *mem = vmm_alloc(4, VMM_WRITE);
    uint8_t *next = vmm_alloc(1, VMM_WRITE);
    KCHECK(mem != NULL && next != NULL);

    KCHECK_EQ(vmm_check_free(mem, 4), VMM_FREE_OK);
    KCHECK_EQ(vmm_check_free(mem, 3), VMM_FREE_WRONG_SIZE);      /* too small  */
    KCHECK_EQ(vmm_check_free(mem, 5), VMM_FREE_WRONG_SIZE);      /* too big    */
    KCHECK_EQ(vmm_check_free(mem, 6), VMM_FREE_WRONG_SIZE);      /* + neighbour */
    KCHECK_EQ(vmm_check_free(mem + PAGE_SIZE, 1), VMM_FREE_NOT_A_BLOCK); /* middle */
    KCHECK_EQ(vmm_check_free(mem + 1, 4), VMM_FREE_OUTSIDE);     /* unaligned  */
    KCHECK_EQ(vmm_check_free(mem, 0), VMM_FREE_OUTSIDE);
    KCHECK_EQ(vmm_check_free((void *)phys_to_virt(0x100000), 1), VMM_FREE_OUTSIDE);
    /* RAM is not device memory: vmm_unmap_physical must refuse it. */
    KCHECK_EQ(vmm_check_unmap_physical(mem, 4 * PAGE_SIZE), VMM_FREE_WRONG_KIND);

    vmm_free(mem, 4);
    KCHECK_EQ(vmm_check_free(mem, 4), VMM_FREE_NOT_A_BLOCK);     /* double free */
    KCHECK_EQ(vmm_check_free(next, 1), VMM_FREE_OK);             /* untouched  */
    vmm_free(next, 1);
    KCHECK_EQ(free_pages_now(), before);
}

KTEST(vmm_physical_mappings_are_owned_exactly)
{
    struct vmm_stats s0, s1;
    vmm_get_stats(&s0);

    /* Some RAM: in the direct map (write-back), so it may be mapped again
     * write-back - but NOT uncached (two cache types for one page). */
    phys_addr_t ram = pmm_alloc_pages(3);
    KCHECK(ram != PHYS_NULL);
    memset(phys_to_virt(ram), 0x5A, 3 * PAGE_SIZE);
    KCHECK(vmm_map_physical(ram, PAGE_SIZE, VMM_UNCACHED) == NULL);

    /* 100 bytes at offset 0x10: one page, address keeps the offset. */
    uint8_t *small = vmm_map_physical(ram + 0x10, 100, 0);
    KCHECK(small != NULL);
    KCHECK_EQ((uintptr_t)small % PAGE_SIZE, 0x10);
    KCHECK_EQ(small[0], 0x5A);
    /* Two-and-a-bit pages starting mid-page: three pages. */
    uint8_t *big = vmm_map_physical(ram + 8, 2 * PAGE_SIZE, VMM_WRITE);
    KCHECK(big != NULL);
    big[2 * PAGE_SIZE - 1] = 0x11;
    KCHECK_EQ(*(uint8_t *)phys_to_virt(ram + 8 + 2 * PAGE_SIZE - 1), 0x11);
    vmm_get_stats(&s1);
    KCHECK_EQ(s1.kva_device_mappings, s0.kva_device_mappings + 2);

    /* Only the exact address and size undo it. */
    KCHECK_EQ(vmm_check_unmap_physical(small, 100), VMM_FREE_OK);
    KCHECK_EQ(vmm_check_unmap_physical(small, PAGE_SIZE), VMM_FREE_WRONG_SIZE); /* 2 pages */
    KCHECK_EQ(vmm_check_unmap_physical(big, 2 * PAGE_SIZE), VMM_FREE_OK);
    KCHECK_EQ(vmm_check_unmap_physical(big, PAGE_SIZE), VMM_FREE_WRONG_SIZE);
    KCHECK_EQ(vmm_check_unmap_physical(big, 4 * PAGE_SIZE), VMM_FREE_WRONG_SIZE);
    KCHECK_EQ(vmm_check_unmap_physical(big + PAGE_SIZE, 100), VMM_FREE_NOT_A_BLOCK);
    KCHECK_EQ(vmm_check_unmap_physical(small, 0), VMM_FREE_OUTSIDE);
    /* And device memory is not RAM: vmm_free must refuse it (it would hand
     * the pages to the page allocator). */
    KCHECK_EQ(vmm_check_free((void *)ALIGN_DOWN((uintptr_t)small, PAGE_SIZE), 1),
              VMM_FREE_WRONG_KIND);

    vmm_unmap_physical(small, 100);
    vmm_unmap_physical(big, 2 * PAGE_SIZE);
    KCHECK_EQ(vmm_check_unmap_physical(small, 100), VMM_FREE_NOT_A_BLOCK);
    uint64_t value;
    KCHECK_EQ(probe_read_u64(big, &value), -EFAULT);            /* gone      */
    /* The RAM itself was not freed by the unmaps: still ours, intact. */
    KCHECK_EQ(*(uint8_t *)phys_to_virt(ram), 0x5A);
    pmm_free_pages(ram, 3);

    vmm_get_stats(&s1);
    KCHECK_EQ(s1.kva_device_mappings, s0.kva_device_mappings);
    KCHECK_EQ(s1.kva_allocations, s0.kva_allocations);
    KCHECK_EQ(s1.kva_used_pages, s0.kva_used_pages);
}

KTEST(vmm_address_space_create_and_destroy_leak_nothing)
{
    /* Warm-up: the first round may grow the kernel heap's caches. */
    struct address_space *space = vmm_space_create();
    KCHECK(space != NULL);
    vmm_space_destroy(space);

    uint64_t before = free_pages_now();
    phys_addr_t shared = pmm_alloc_page_zeroed();
    KCHECK(shared != PHYS_NULL);
    space = vmm_space_create();
    KCHECK(space != NULL);
    /* Private pages in two far-apart places (separate table paths) and a
     * shared one, which destroy must NOT free. */
    const uintptr_t where[3] = { 0x400000, 0x400000 + PAGE_SIZE, 0x00007f0000000000ull };
    for (int i = 0; i < 3; i++) {
        phys_addr_t page = pmm_alloc_page_zeroed();
        KCHECK(page != PHYS_NULL);
        KCHECK_EQ(vmm_map_page(space, where[i], page, VMM_USER | VMM_WRITE), 0);
    }
    KCHECK_EQ(vmm_map_page(space, 0x800000, shared, VMM_USER | VMM_SHARED), 0);
    KCHECK(free_pages_now() < before);
    vmm_space_destroy(space);

    KCHECK_EQ(free_pages_now() + 1, before);    /* only `shared` remains */
    pmm_free_page(shared);
    KCHECK_EQ(free_pages_now(), before);
}

KTEST(vmm_query_is_exact_at_page_boundaries)
{
    struct address_space *k = vmm_kernel_space();

    /* Lower half: the last page of one page table and the first of the
     * next (2 MiB apart in table terms), each translated exactly. */
    uint64_t before = free_pages_now();
    phys_addr_t a = pmm_alloc_page(), b = pmm_alloc_page();
    KCHECK(a != PHYS_NULL && b != PHYS_NULL);
    uintptr_t edge = TEST_LOWER_VA + HUGE_PAGE_SIZE;
    KCHECK_EQ(vmm_map_page(k, edge - PAGE_SIZE, a, VMM_USER), 0);
    KCHECK_EQ(vmm_map_page(k, edge, b, VMM_USER | VMM_WRITE), 0);
    phys_addr_t pa;
    unsigned flags;
    KCHECK(vmm_query(k, edge - 1, &pa, &flags));
    KCHECK_EQ(pa, a + PAGE_SIZE - 1);
    KCHECK(!(flags & VMM_WRITE));
    KCHECK(vmm_query(k, edge, &pa, &flags));
    KCHECK_EQ(pa, b);
    KCHECK(flags & VMM_WRITE);
    KCHECK(!vmm_query(k, edge + PAGE_SIZE, NULL, NULL));
    KCHECK(!vmm_query(k, edge - 2 * PAGE_SIZE, NULL, NULL));
    KCHECK_EQ(vmm_unmap_page(k, edge - PAGE_SIZE, NULL), 0);
    KCHECK_EQ(vmm_unmap_page(k, edge, NULL), 0);
    pmm_free_page(a);
    pmm_free_page(b);
    KCHECK_EQ(free_pages_now(), before);

    /* Upper half: around every 2 MiB boundary of the direct map's first
     * 64 MiB (huge pages where the RAM allows), the translation is linear:
     * the byte before and the byte at each boundary. */
    int checked = 0;
    for (phys_addr_t p = HUGE_PAGE_SIZE; p < 64ull << 20; p += HUGE_PAGE_SIZE) {
        uintptr_t va = (uintptr_t)phys_to_virt(p);
        if (!vmm_query(k, va - 1, &pa, &flags) || !vmm_query(k, va, NULL, NULL))
            continue;
        KCHECK_EQ(pa, p - 1);
        KCHECK(vmm_query(k, va, &pa, &flags));
        KCHECK_EQ(pa, p);
        KCHECK(!(flags & VMM_EXEC));
        checked++;
    }
    KCHECK(checked > 4);
}

/* ---------------------------------------- deferred frees (K355) -- */
/*
 * vmm_free holds a freed block's address and frames back until one
 * batched TLB flush (vmm.c, "DEFERRED FREES"). These tests prove the
 * ordering that makes that safe: nothing is reused before the flush,
 * everything is given back by it, and memory pressure forces it. The
 * first two pause the other CPUs, so nobody else frees or purges in
 * between and the counts are exact. The proof that no other CPU reads
 * through a stale translation is tlb_kernel_unmap_stress_with_readers_on_
 * other_cpus (tlb_test.c).
 */

static uint64_t kernel_free_changes(enum tlb_cause cause)
{
    struct tlb_cause_counts all[TLB_CAUSES];
    uint64_t lazy;
    tlb_stats_total(all, &lazy);
    return all[cause].changes;
}

KTEST(vmm_free_reuses_nothing_before_the_batched_flush)
{
    enum { PAGES = 4, OTHERS = 8 };
    smp_pause_others();
    vmm_kva_purge();                    /* an empty list: no purge is due */
    struct vmm_stats s0, s1, s2;
    vmm_get_stats(&s0);
    uint64_t free_before = free_pages_now();

    uint8_t *block = vmm_alloc(PAGES, VMM_WRITE);
    phys_addr_t frames[PAGES] = { 0 };
    bool mapped = block != NULL;
    for (size_t i = 0; mapped && i < PAGES; i++)
        mapped = vmm_query(vmm_kernel_space(), (uintptr_t)block + i * PAGE_SIZE,
                           &frames[i], NULL);
    if (block != NULL) {
        memset(block, 0x3C, PAGES * PAGE_SIZE);
        vmm_free(block, PAGES);
    }
    vmm_get_stats(&s1);
    /* Deferred frames (and a page table only they used) count as free
     * at once: exact, before any flush. */
    uint64_t free_after_free = free_pages_now();

    /* Deferred: on the list, not purged, gone for this CPU, its frames
     * still allocated, and the block no longer freeable (double free). */
    uint64_t value;
    int gone = block != NULL ? probe_read_u64(block, &value) : 0;
    bool frames_held = true;
    for (size_t i = 0; i < PAGES; i++)
        frames_held = frames_held && pmm_check_free(frames[i], 1) == PMM_FREE_OK;
    enum vmm_free_status again = vmm_check_free(block, PAGES);

    /* New blocks never get its address (or its guard page's). */
    void *others[OTHERS] = { NULL };
    bool reused = false;
    for (size_t i = 0; i < OTHERS; i++) {
        others[i] = vmm_alloc(PAGES, VMM_WRITE);
        uintptr_t o = (uintptr_t)others[i];
        if (o != 0 && o + PAGES * PAGE_SIZE > (uintptr_t)block - PAGE_SIZE &&
            o - PAGE_SIZE < (uintptr_t)block + PAGES * PAGE_SIZE)
            reused = true;
    }
    for (size_t i = 0; i < OTHERS; i++)
        if (others[i] != NULL)
            vmm_free(others[i], PAGES);

    /* The flush: every frame free now, the list empty. */
    size_t given_back = vmm_kva_purge();
    bool frames_free = true;
    for (size_t i = 0; i < PAGES; i++)
        frames_free = frames_free && pmm_check_free(frames[i], 1) == PMM_FREE_NOT_ALLOCATED;
    vmm_get_stats(&s2);
    smp_resume_others();

    KCHECK(block != NULL);
    KCHECK(mapped);
    KCHECK_EQ(s0.kva_deferred_blocks, 0);
    KCHECK_EQ(s1.kva_deferred_blocks, 1);
    KCHECK_EQ(s1.kva_deferred_pages, PAGES);
    KCHECK_EQ(s1.kva_purges, s0.kva_purges);
    KCHECK_EQ(gone, -EFAULT);
    KCHECK(frames_held);
    KCHECK_EQ(again, VMM_FREE_NOT_A_BLOCK);
    KCHECK(!reused);
    /* The blocks' frames, and the page tables only they used. */
    KCHECK(given_back >= (size_t)PAGES * (OTHERS + 1));
    KCHECK_EQ(free_after_free, free_before);
    KCHECK(frames_free);
    KCHECK_EQ(s2.kva_deferred_blocks, 0);
    KCHECK_EQ(s2.kva_deferred_pages, 0);
    KCHECK_EQ(s2.kva_purges, s0.kva_purges + 1);
    KCHECK_EQ(s2.kva_used_pages, s0.kva_used_pages);
}

KTEST(vmm_free_batches_one_flush_for_many_blocks)
{
    /* 64 one-page blocks (vmm.c: DEFER_MAX_BLOCKS): the 64th free makes
     * a purge due and runs it - one shootdown for all of them. */
    enum { BLOCKS = 64 };
    static void *blocks[BLOCKS];
    smp_pause_others();
    vmm_kva_purge();
    struct vmm_stats s0, s1, s2;
    vmm_get_stats(&s0);
    uint64_t batch0 = kernel_free_changes(TLB_CAUSE_KERNEL_FREE);
    uint64_t local0 = kernel_free_changes(TLB_CAUSE_KERNEL_FREE_LOCAL);
    bool allocated = true;
    for (size_t i = 0; i < BLOCKS; i++) {
        blocks[i] = vmm_alloc(1, VMM_WRITE);
        allocated = allocated && blocks[i] != NULL;
    }
    for (size_t i = 0; i + 1 < BLOCKS; i++)
        if (blocks[i] != NULL)
            vmm_free(blocks[i], 1);
    vmm_get_stats(&s1);                 /* 63 waiting */
    if (blocks[BLOCKS - 1] != NULL)
        vmm_free(blocks[BLOCKS - 1], 1);
    vmm_get_stats(&s2);
    uint64_t batch = kernel_free_changes(TLB_CAUSE_KERNEL_FREE) - batch0;
    uint64_t local = kernel_free_changes(TLB_CAUSE_KERNEL_FREE_LOCAL) - local0;
    smp_resume_others();

    kprintf("\n      %d frees: %lu local invalidations, %lu batched flush(es)\n      ",
            BLOCKS, local, batch);
    KCHECK(allocated);
    KCHECK_EQ(s1.kva_deferred_blocks, BLOCKS - 1);
    KCHECK_EQ(s1.kva_purges, s0.kva_purges);
    KCHECK_EQ(s2.kva_deferred_blocks, 0);
    KCHECK_EQ(s2.kva_purges, s0.kva_purges + 1);
    KCHECK_EQ(s2.kva_deferred_frees, s0.kva_deferred_frees + BLOCKS);
    KCHECK_EQ(local, BLOCKS);
    KCHECK_EQ(batch, 1);
    KCHECK_EQ(s2.kva_used_pages, s0.kva_used_pages);
}

KTEST(vmm_deferred_pages_are_given_out_when_memory_runs_out)
{
    /* Freed blocks' frames count as free (pmm.h, DEFERRED PAGES): so an
     * allocator that has nothing else left must get them, by forcing the
     * flush - every page the statistics call free can be allocated. */
    vmm_kva_purge();
    void *block = vmm_alloc(8, VMM_WRITE);
    KCHECK(block != NULL);
    if (block == NULL)
        return;
    /* Paused, so no other CPU's purge comes between the free and the
     * count. */
    struct pmm_stats p0;
    smp_pause_others();
    vmm_free(block, 8);
    pmm_get_stats(&p0);
    smp_resume_others();
    pmm_shortage_handler saved = pmm_set_shortage_handler(NULL);
    phys_addr_t list = PHYS_NULL;
    uint64_t taken = 0;
    for (;;) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        *(phys_addr_t *)phys_to_virt(page) = list;
        list = page;
        taken++;
    }
    struct pmm_stats p1;
    struct vmm_stats v1;
    pmm_get_stats(&p1);
    vmm_get_stats(&v1);
    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    pmm_set_shortage_handler(saved);

    kprintf("\n      %lu pages taken; %lu were deferred before\n      ", taken,
            p0.deferred_pages);
    KCHECK(p0.deferred_pages >= 8);     /* ours, at least, waited */
    /* Nothing is left deferred when allocation fails (nor free at all). */
    KCHECK_EQ(p1.deferred_pages, 0);
    KCHECK_EQ(p1.free_pages, 0);
    KCHECK_EQ(v1.kva_deferred_pages, 0);
    KCHECK(taken > 0);
}

/* The kernel area, filled with mappings of one stretch of RAM. */
#define FILL_MAX 2048
static struct { void *address; size_t pages; } fill[FILL_MAX];
static size_t fill_count;

/* Map `ram` (FILL_RUN pages) again and again, largest pieces first,
 * until not even one page fits. False if the table overflowed. */
#define FILL_RUN 512
static bool fill_kernel_area(phys_addr_t ram)
{
    for (size_t pages = FILL_RUN; pages >= 1; pages /= 2) {
        for (;;) {
            if (fill_count == FILL_MAX)
                return false;
            void *p = vmm_map_physical(ram, pages * PAGE_SIZE, 0);
            if (p == NULL)
                break;
            fill[fill_count].address = p;
            fill[fill_count].pages = pages;
            fill_count++;
        }
    }
    return true;
}

KTEST(vmm_full_kernel_area_reuses_deferred_blocks_after_a_flush)
{
    /* When the kernel area has no room left but freed blocks wait for
     * their flush, vmm_alloc must flush and use their room. Fill the area
     * (1 GiB of addresses: mappings of one 2 MiB stretch of RAM, so it
     * costs page tables only), open one hole, put a block there and free
     * it: the next vmm_alloc can only succeed through the purge. The
     * area is full for about a second; nobody else should need it then. */
    phys_addr_t ram = pmm_alloc_pages(FILL_RUN);
    KCHECK(ram != PHYS_NULL);
    if (ram == PHYS_NULL)
        return;
    vmm_kva_purge();
    fill_count = 0;
    bool fitted = fill_kernel_area(ram);
    /* A hole: one of the biggest mappings goes (at once: device unmaps
     * are never deferred), a block takes part of it, the rest is filled. */
    bool holed = fill_count > 0 && fill[0].pages == FILL_RUN;
    void *block = NULL;
    if (holed) {
        vmm_unmap_physical(fill[0].address, FILL_RUN * PAGE_SIZE);
        fill[0].address = NULL;
        block = vmm_alloc(4, VMM_WRITE);
        fitted = fitted && fill_kernel_area(ram);
    }
    struct vmm_stats s0, s1;
    vmm_get_stats(&s0);
    void *full = vmm_alloc(1, VMM_WRITE);      /* must fail: really full */
    if (full != NULL)
        vmm_free(full, 1);
    void *again = NULL;
    if (block != NULL) {
        vmm_free(block, 4);
        again = vmm_alloc(4, VMM_WRITE);        /* only after a purge */
    }
    vmm_get_stats(&s1);

    if (again != NULL)
        vmm_free(again, 4);
    for (size_t i = 0; i < fill_count; i++)
        if (fill[i].address != NULL)
            vmm_unmap_physical(fill[i].address, fill[i].pages * PAGE_SIZE);
    vmm_kva_purge();
    pmm_free_pages(ram, FILL_RUN);

    kprintf("\n      %zu mappings filled the area; the freed block came back at %p "
            "(was %p)\n      ", fill_count, again, block);
    KCHECK(fitted);
    KCHECK(holed);
    KCHECK(block != NULL);
    KCHECK(full == NULL);
    KCHECK(again != NULL);
    KCHECK(s1.kva_purges > s0.kva_purges);
}

/*
 * A stale translation after a deferred free (G1b, from an outside review):
 * free, access, purge, allocate - with readers on the other CPUs.
 *
 * Readers keep reading the first word of a kernel block, so their CPUs
 * hold its translation. The block is freed (deferred: not present, its
 * frame still held), read on (a reader may still see the OLD bytes
 * through its cached translation, or fault - nothing else), purged (from
 * then on every read faults, on every CPU), and its frame allocated
 * again and filled with new bytes: no reader may ever see those. The
 * promise checked is the one DEFERRED FREES (vmm.c) makes: no frame is
 * reused while any CPU may still translate to it. With TEST_SMP=1 the
 * one reader shares the CPU (the freeing CPU's own invlpg is checked).
 */
#define STALE_OLD 0x01D0B1E55ED0C0DEull     /* the block's bytes            */
#define STALE_NEW 0x2EE0FFEEDEADBEEFull     /* its frame's next owner's      */
enum { STALE_READERS_MAX = 3 };
enum stale_phase { STALE_MAPPED, STALE_FREED, STALE_PURGED, STALE_REUSED, STALE_STOP };

static struct {
    uint64_t *block;
    uint32_t phase;                     /* enum stale_phase; atomic          */
    struct {
        uint64_t reads;                 /* atomic: the main side waits on it */
        uint64_t old_after_purge;       /* the old bytes after the purge     */
        uint64_t new_seen;              /* the next owner's bytes: a leak    */
        uint64_t wrong;                 /* anything else, before the purge   */
        uint64_t elsewhere;             /* after the purge: the ADDRESS was
                                         * given to another allocation and
                                         * shows its bytes - not our frame
                                         * (it holds only OLD, then NEW)     */
        uint64_t early_faults;          /* faults before the free            */
        uint64_t faults_freed;          /* faults between free and purge     */
        uint64_t old_freed;             /* old bytes between free and purge  */
        uint64_t faults_after_purge;
        uint64_t cpus_seen;             /* bit per CPU it read on            */
    } reader[STALE_READERS_MAX];
} stale;

static int stale_reader(void *argument)
{
    uint32_t me = (uint32_t)(uintptr_t)argument;
    for (;;) {
        /* The phase BEFORE the read: a purge that returned before this
         * load has removed every CPU's translation. */
        uint32_t phase = __atomic_load_n(&stale.phase, __ATOMIC_ACQUIRE);
        if (phase == STALE_STOP)
            break;
        uint64_t value = 0;
        uint64_t flags = irq_save();    /* (the CPU it read on, exactly) */
        int err = probe_read_u64(stale.block, &value);
        uint32_t cpu = this_cpu_index();
        irq_restore(flags);
        stale.reader[me].cpus_seen |= 1ull << (cpu % 64);
        if (err == 0 && value == STALE_NEW)
            stale.reader[me].new_seen++;
        else if (err == 0 && value != STALE_OLD && phase >= STALE_PURGED)
            stale.reader[me].elsewhere++;
        else if (err == 0 && value != STALE_OLD)
            stale.reader[me].wrong++;
        else if (err == 0 && phase >= STALE_PURGED)
            stale.reader[me].old_after_purge++;
        else if (err == 0 && phase == STALE_FREED)
            stale.reader[me].old_freed++;
        else if (err != 0 && phase == STALE_MAPPED)
            stale.reader[me].early_faults++;
        else if (err != 0 && phase == STALE_FREED)
            stale.reader[me].faults_freed++;
        else if (err != 0)
            stale.reader[me].faults_after_purge++;
        __atomic_add_fetch(&stale.reader[me].reads, 1, __ATOMIC_RELEASE);
        /* A short pause: four CPUs probing without a break starve the
         * emulator's timers (as sched_cpu_test.c's clock readers). */
        for (int i = 0; i < 64; i++)
            cpu_relax();
    }
    return 0;
}

/* Let every reader do `more` reads from now (up to 5 s). */
static bool stale_let_readers_read(uint32_t readers, uint64_t more)
{
    uint64_t target[STALE_READERS_MAX];
    for (uint32_t i = 0; i < readers; i++)
        target[i] = __atomic_load_n(&stale.reader[i].reads, __ATOMIC_ACQUIRE) + more;
    uint64_t deadline = timer_uptime_ns() + 5000000000ull;
    for (uint32_t i = 0; i < readers; i++)
        while (__atomic_load_n(&stale.reader[i].reads, __ATOMIC_ACQUIRE) < target[i]) {
            if (timer_uptime_ns() > deadline)
                return false;
            thread_yield();
        }
    return true;
}

KTEST(vmm_no_cpu_sees_a_freed_frame_through_a_stale_translation)
{
    uint32_t cpus = 0;
    for (uint64_t online = smp_online_cpus(); online != 0; online &= online - 1)
        cpus++;
    uint32_t readers = cpus > 1 ? cpus - 1 : 1;
    if (readers > STALE_READERS_MAX)
        readers = STALE_READERS_MAX;
    memset(&stale, 0, sizeof stale);
    vmm_kva_purge();                    /* an empty list: ours is the only block */
    stale.block = vmm_alloc(1, VMM_WRITE);
    KCHECK(stale.block != NULL);
    phys_addr_t frame = PHYS_NULL;
    KCHECK(vmm_query(vmm_kernel_space(), (uintptr_t)stale.block, &frame, NULL));
    *stale.block = STALE_OLD;
    __atomic_store_n(&stale.phase, STALE_MAPPED, __ATOMIC_RELEASE);

    struct thread *t[STALE_READERS_MAX] = { NULL };
    bool started = true;
    for (uint32_t i = 0; i < readers; i++) {
        t[i] = thread_create("stale reader", stale_reader, (void *)(uintptr_t)i);
        started &= t[i] != NULL;
    }
    /* No KCHECK from here until the readers are joined. */
    bool read_mapped = started && stale_let_readers_read(readers, 2000);

    /* Free: deferred. The readers' CPUs may still translate. */
    vmm_free(stale.block, 1);
    __atomic_store_n(&stale.phase, STALE_FREED, __ATOMIC_RELEASE);
    bool read_freed = started && stale_let_readers_read(readers, 2000);
    bool held_before_purge = pmm_check_free(frame, 1) == PMM_FREE_OK;

    /* Purge: from its return on, nobody translates to the frame. */
    vmm_kva_purge();
    __atomic_store_n(&stale.phase, STALE_PURGED, __ATOMIC_RELEASE);
    bool free_after_purge = pmm_check_free(frame, 1) == PMM_FREE_NOT_ALLOCATED;
    bool read_purged = started && stale_let_readers_read(readers, 2000);

    /* Allocate: the frame gets a new owner and new bytes. */
    phys_addr_t list = PHYS_NULL;
    bool got_frame = false;
    for (int i = 0; i < 65536 && !got_frame; i++) {
        phys_addr_t page = pmm_alloc_page();
        if (page == PHYS_NULL)
            break;
        if (page == frame) {
            got_frame = true;
            break;
        }
        *(phys_addr_t *)phys_to_virt(page) = list;
        list = page;
    }
    if (got_frame)
        *(uint64_t *)phys_to_virt(frame) = STALE_NEW;
    __atomic_store_n(&stale.phase, STALE_REUSED, __ATOMIC_RELEASE);
    bool read_reused = started && stale_let_readers_read(readers, 2000);

    __atomic_store_n(&stale.phase, STALE_STOP, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < readers; i++)
        if (t[i] != NULL)
            thread_join(t[i]);
    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }
    if (got_frame)
        pmm_free_page(frame);

    uint64_t cpus_seen = 0, old_freed = 0, faults_freed = 0;
    kprintf("\n      %u reader(s):", readers);
    for (uint32_t i = 0; i < readers; i++) {
        cpus_seen |= stale.reader[i].cpus_seen;
        old_freed += stale.reader[i].old_freed;
        faults_freed += stale.reader[i].faults_freed;
        kprintf(" [%lu reads; after the free %lu old, %lu faults; after the purge %lu faults,"
                " %lu reused elsewhere]",
                stale.reader[i].reads, stale.reader[i].old_freed, stale.reader[i].faults_freed,
                stale.reader[i].faults_after_purge, stale.reader[i].elsewhere);
    }
    uint32_t on_cpus = 0;
    for (uint64_t m = cpus_seen; m != 0; m &= m - 1)
        on_cpus++;
    kprintf("\n      on %u CPU(s); the frame came back: %s\n      ", on_cpus,
            got_frame ? "yes" : "no");

    KCHECK(started);
    KCHECK(read_mapped && read_freed && read_purged && read_reused);
    KCHECK(held_before_purge);          /* no reuse before the purge     */
    KCHECK(free_after_purge);
    KCHECK(got_frame);
    for (uint32_t i = 0; i < readers; i++) {
        KCHECK_EQ(stale.reader[i].early_faults, 0);
        KCHECK_EQ(stale.reader[i].wrong, 0);
        KCHECK_EQ(stale.reader[i].new_seen, 0);         /* never the new bytes */
        KCHECK_EQ(stale.reader[i].old_after_purge, 0);  /* gone everywhere     */
        KCHECK(stale.reader[i].faults_after_purge > 0);
    }
    if (cpus > 1)
        KCHECK(on_cpus > 1);            /* it really ran on other CPUs   */
}

/* K222: programs' page tables are counted (vmm_user_table_pages) and the
 * leak checks count them as in use - a table freed under a LIVE program
 * (reclaim's vmm_unmap_if taking the last page of a 2 MiB range) moves a
 * page from "user tables" to "free", and the comparable count holds.
 * Another program may make or free tables meanwhile: the counter is read
 * around each step and the step retried a few times if it moved. */
KTEST(vmm_user_tables_are_counted_and_a_live_programs_freed_table_is_no_leak)
{
    struct address_space *space = vmm_space_create();
    KCHECK(space != NULL);
    if (space == NULL)
        return;
    const uintptr_t va = 0x0000500000000000ull;    /* a path of its own */
    phys_addr_t page = pmm_alloc_page_zeroed();
    KCHECK(page != PHYS_NULL);
    bool mapped_right = false, unmapped_right = false;
    for (int attempt = 0; attempt < 5 && !mapped_right; attempt++) {
        uint64_t u0 = vmm_user_table_pages();
        KCHECK_EQ(vmm_map_page(space, va, page, VMM_USER | VMM_WRITE), 0);
        mapped_right = vmm_user_table_pages() == u0 + 3;    /* PDPT, PD, PT */
        if (!mapped_right) {
            KCHECK_EQ(vmm_unmap_if(space, va, page, NULL), 0);
        }
    }
    KCHECK(mapped_right);
    for (int attempt = 0; attempt < 5 && !unmapped_right; attempt++) {
        uint64_t u1 = vmm_user_table_pages();
        KCHECK_EQ(vmm_unmap_if(space, va, page, NULL), 0);
        unmapped_right = vmm_user_table_pages() + 3 == u1;  /* every empty table goes */
        if (!unmapped_right)
            KCHECK_EQ(vmm_map_page(space, va, page, VMM_USER | VMM_WRITE), 0);
    }
    KCHECK(unmapped_right);
    pmm_free_page(page);
    /* The space itself still holds its top-level table, counted until the
     * space goes. */
    uint64_t u2 = vmm_user_table_pages();
    vmm_space_destroy(space);
    KCHECK(vmm_user_table_pages() < u2);
}

/*
 * Audit MM-17: a kernel-mode page fault fills in a program's page only at
 * the user-copy instructions (three since K1071's writable check). Every other entry of the exception
 * table (the probes, the MSR writes) is not a copy to or from a program;
 * before, a fault at any of them went into the program's fault path and
 * could page in, copy on write or count an out-of-memory against it.
 */
extern const uint64_t user_access_instructions[3];
extern const char cpu_power_msr_write_access[];

KTEST(only_the_user_copy_instructions_may_page_in_from_the_kernel)
{
    /* The two are real exception-table entries... */
    KCHECK(extable_find_fixup(user_access_instructions[0]) != 0);
    KCHECK(extable_find_fixup(user_access_instructions[1]) != 0);
    KCHECK(mm_is_user_access_instruction(user_access_instructions[0]));
    KCHECK(mm_is_user_access_instruction(user_access_instructions[1]));
    KCHECK(extable_find_fixup(user_access_instructions[2]) != 0);
    KCHECK(mm_is_user_access_instruction(user_access_instructions[2]));
    /* ...and another entry, with a fixup of its own, is not one. */
    KCHECK(extable_find_fixup((uint64_t)cpu_power_msr_write_access) != 0);
    KCHECK(!mm_is_user_access_instruction((uint64_t)cpu_power_msr_write_access));
    KCHECK(!mm_is_user_access_instruction(0));
}

/*
 * Audit MM-7: a range walk skips upper tables that are missing. Pages put
 * at the edges a skip could get wrong (each side of a 2 MiB, a 1 GiB and
 * a 512 GiB boundary, and the first and last page of the range) are all
 * found by unmap, protect and dirty harvesting over a 600 GiB range, and
 * nothing outside it is touched; and the walk over that range takes far
 * less than the 157 million entries it used to look at (seconds).
 */
static void count_page(const struct vmm_page_info *info, void *context)
{
    (void)info;
    (*(size_t *)context)++;
}

KTEST(range_walks_skip_missing_tables_and_miss_no_page)
{
    struct address_space *s = vmm_space_create();
    phys_addr_t frame = pmm_alloc_page();
    KCHECK(s != NULL && frame != PHYS_NULL);
    if (s == NULL || frame == PHYS_NULL) {
        if (s != NULL)
            vmm_space_destroy(s);
        if (frame != PHYS_NULL)
            pmm_free_page(frame);
        return;
    }
    const uintptr_t first = 0x400000ull;                       /* 4 MiB */
    const size_t pages = (600ull << 30) / PAGE_SIZE;           /* 600 GiB */
    const uintptr_t at[] = {
        first,                                                 /* the first page */
        (2ull << 20) * 5 - PAGE_SIZE, (2ull << 20) * 5,        /* a 2 MiB edge */
        (1ull << 30) * 3 - PAGE_SIZE, (1ull << 30) * 3,        /* a 1 GiB edge */
        (512ull << 30) - PAGE_SIZE, (512ull << 30),            /* a 512 GiB edge */
        first + (pages - 1) * PAGE_SIZE,                       /* the last page */
    };
    const size_t n = sizeof at / sizeof at[0];
    const uintptr_t outside = first + pages * PAGE_SIZE;       /* just past it */
    bool mapped = true;
    for (size_t i = 0; i < n; i++)
        mapped = mapped && vmm_map_page(s, at[i], frame, VMM_USER | VMM_WRITE | VMM_SHARED) == 0;
    mapped = mapped && vmm_map_page(s, outside, frame, VMM_USER | VMM_WRITE | VMM_SHARED) == 0;
    KCHECK(mapped);

    /* All there; protect finds each one. (Harvesting walks the same way;
     * no CPU wrote to them, so it finds no dirty page, only must not
     * fail or stop early.) */
    for (size_t i = 0; i < n; i++) {
        phys_addr_t pa;
        KCHECK(vmm_query(s, at[i], &pa, NULL) && pa == frame);
    }
    KCHECK_EQ(vmm_protect_range(s, first, pages, VMM_USER, VMM_USER), (int64_t)n);
    size_t harvested = 0;
    KCHECK_EQ(vmm_harvest_dirty(s, first, pages, count_page, &harvested), 0);
    KCHECK_EQ(harvested, 0);
    uint64_t t0 = timer_uptime_ms();
    int64_t unmapped = vmm_unmap_range(s, first, pages, NULL, NULL);
    uint64_t took = timer_uptime_ms() - t0;
    KCHECK_EQ(unmapped, (int64_t)n);
    for (size_t i = 0; i < n; i++)
        KCHECK(!vmm_query(s, at[i], NULL, NULL));
    KCHECK(vmm_query(s, outside, NULL, NULL));                  /* not in the range */
    KCHECK(took < 500);                                          /* was seconds */
    KCHECK_EQ(vmm_unmap_range(s, outside, 1, NULL, NULL), 1);
    vmm_space_destroy(s);
    pmm_free_page(frame);
}

/*
 * K828: the direct map maps an entry's edge page only if all of it is RAM:
 * a page shared with device registers or the kernel image must not get a
 * write-back RAM mapping.
 */
KTEST(the_direct_map_takes_an_edge_page_only_if_all_of_it_is_ram)
{
    const struct boot_memory_region map[] = {
        { 0x10000, 0x1800, BOOT_MEMORY_USABLE },        /* ends mid-page 0x11000 */
        { 0x11800, 0x800, BOOT_MEMORY_RESERVED },       /* ... next to a device */
        { 0x20000, 0x1800, BOOT_MEMORY_USABLE },        /* ends mid-page 0x21000 */
        { 0x21800, 0x2800, BOOT_MEMORY_ACPI_RECLAIMABLE }, /* ... next to more RAM */
        { 0x30000, 0x800, BOOT_MEMORY_USABLE },         /* half a page, then */
        { 0x30800, 0x800, BOOT_MEMORY_KERNEL },         /* the kernel image */
        { 0x40000, 0x800, BOOT_MEMORY_USABLE },         /* half a page, then a gap */
    };
    size_t n = sizeof map / sizeof map[0];
    KCHECK(vmm_page_wholly_ram(map, n, 0x10000));       /* all usable */
    KCHECK(!vmm_page_wholly_ram(map, n, 0x11000));      /* half a device's */
    KCHECK(vmm_page_wholly_ram(map, n, 0x21000));       /* usable then ACPI: RAM */
    KCHECK(!vmm_page_wholly_ram(map, n, 0x30000));      /* half the kernel's */
    KCHECK(!vmm_page_wholly_ram(map, n, 0x40000));      /* half nothing */
    KCHECK(!vmm_page_wholly_ram(map, n, 0x50000));      /* not in the map */
    KCHECK(!vmm_page_wholly_ram(map, n, 0x10800));      /* not a page address */
}

/*
 * K843: a batched unmap (reclaim's, K830) that empties page tables frees
 * them at the batch's flush - not leaving them in place, charged to the
 * program, until a later unmap of the range or the program's end. The
 * charge goes back at the unmap, the pages (still "tables" in the counts)
 * after the flush. The space here has a counting account of its own; the
 * table counter is shared with every other program, so each step is
 * retried a few times if another one moved it.
 */
struct counting_account {
    struct vmm_table_account base;
    int64_t                  tables;
};

static int count_charge(struct vmm_table_account *account)
{
    ((struct counting_account *)account)->tables++;
    return 0;
}

static void count_uncharge(struct vmm_table_account *account, size_t tables)
{
    ((struct counting_account *)account)->tables -= (int64_t)tables;
}

KTEST(vmm_a_batched_unmap_frees_the_tables_it_empties_at_the_flush)
{
    struct address_space *space = vmm_space_create();
    KCHECK(space != NULL);
    if (space == NULL)
        return;
    static struct counting_account account = {
        .base = { .charge = count_charge, .uncharge = count_uncharge } };
    account.tables = 0;
    vmm_space_set_account(space, &account.base);
    const uintptr_t va = 0x0000500000000000ull;    /* a path of its own */
    phys_addr_t page = pmm_alloc_page_zeroed();
    KCHECK(page != PHYS_NULL);
    bool right = false;
    int64_t charged_after_unmap = -1;
    size_t pending = 0;
    for (int attempt = 0; attempt < 5 && !right; attempt++) {
        KCHECK_EQ(vmm_map_page(space, va, page, VMM_USER | VMM_WRITE), 0);
        KCHECK_EQ(account.tables, 3);              /* PDPT, PD, PT */
        uint64_t u0 = vmm_user_table_pages();
        struct vmm_unmap_batch batch = { 0 };
        bool dirty = true;
        KCHECK_EQ(vmm_unmap_if_batched(space, va, page, &dirty, &batch), 0);
        KCHECK(!dirty);
        charged_after_unmap = account.tables;
        pending = batch.table_count;
        bool counted_until_flush = vmm_user_table_pages() == u0;
        vmm_unmap_batch_flush(&batch);
        right = counted_until_flush && vmm_user_table_pages() + 3 == u0;
        KCHECK_EQ(batch.table_count, 0);
    }
    KCHECK(right);
    KCHECK_EQ(charged_after_unmap, 0);             /* given back at the unmap */
    KCHECK_EQ(pending, 3);
    KCHECK(!vmm_query(space, va, NULL, NULL));
    /* And the path is made again on demand. */
    KCHECK_EQ(vmm_map_page(space, va, page, VMM_USER | VMM_WRITE), 0);
    KCHECK_EQ(vmm_unmap_if(space, va, page, NULL), 0);
    KCHECK_EQ(account.tables, 0);
    pmm_free_page(page);
    vmm_space_destroy(space);
}

/* More emptied tables than one batch holds: the unmap flushes first, and
 * nothing is lost or kept (a stretch of spaced-out pages, each with a
 * path of its own below one PDPT). */
KTEST(vmm_a_batch_full_of_emptied_tables_flushes_early_and_keeps_none)
{
    struct address_space *space = vmm_space_create();
    KCHECK(space != NULL);
    if (space == NULL)
        return;
    static struct counting_account account = {
        .base = { .charge = count_charge, .uncharge = count_uncharge } };
    account.tables = 0;
    vmm_space_set_account(space, &account.base);
    enum { PAGES = 20 };                            /* 20 x (PD + PT) > 24 */
    const uintptr_t base = 0x0000510000000000ull;
    const uintptr_t step = 1ull << 30;              /* one PD per page */
    phys_addr_t page = pmm_alloc_page_zeroed();
    KCHECK(page != PHYS_NULL);
    for (int i = 0; i < PAGES; i++)
        KCHECK_EQ(vmm_map_page(space, base + (uintptr_t)i * step, page,
                               VMM_USER | VMM_WRITE | VMM_SHARED), 0);
    KCHECK_EQ(account.tables, 1 + 2 * PAGES);
    struct vmm_unmap_batch batch = { 0 };
    for (int i = 0; i < PAGES; i++) {
        KCHECK_EQ(vmm_unmap_if_batched(space, base + (uintptr_t)i * step, page, NULL, &batch),
                  0);
        KCHECK(batch.table_count <= VMM_BATCH_TABLES);
    }
    vmm_unmap_batch_flush(&batch);
    KCHECK_EQ(account.tables, 0);
    for (int i = 0; i < PAGES; i++)
        KCHECK(!vmm_query(space, base + (uintptr_t)i * step, NULL, NULL));
    pmm_free_page(page);
    vmm_space_destroy(space);
}

/*
 * K1071 (audit 11, net-correctness): recv checked a buffer writable by
 * reading each page's first byte and writing it back, which undid a write
 * another thread of the program made in between. user_fault_in_writable
 * writes nothing new (an atomic OR with 0): with another thread adding to
 * the very word for 200 ms (on another processor with TEST_SMP=4), not one
 * addition is lost. A read-only
 * page is still refused, and its byte stays as it was.
 */
#define WRITABLE_RUN_MS 200

static volatile uint64_t *bump_word;
static volatile bool bumps_stop;
static uint64_t bumps_made;

static int bump_main(void *argument)
{
    (void)argument;
    uint64_t n = 0;
    while (!__atomic_load_n(&bumps_stop, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(bump_word, 1, __ATOMIC_RELAXED);
        n++;
    }
    bumps_made = n;
    return 0;
}

KTEST(a_buffer_checked_writable_keeps_what_another_thread_writes)
{
    struct address_space *s = vmm_space_create();
    phys_addr_t page = pmm_alloc_page(), read_only = pmm_alloc_page();
    KCHECK(s != NULL && page != PHYS_NULL && read_only != PHYS_NULL);
    bool mapped = s != NULL && page != PHYS_NULL && read_only != PHYS_NULL &&
                  vmm_map_page(s, TEST_LOWER_VA, page, VMM_USER | VMM_WRITE | VMM_SHARED) == 0 &&
                  vmm_map_page(s, TEST_LOWER_VA + PAGE_SIZE, read_only,
                               VMM_USER | VMM_SHARED) == 0;
    KCHECK(mapped);
    if (!mapped)
        goto out;
    bump_word = phys_to_virt(page);
    *bump_word = 0;
    *(volatile uint8_t *)phys_to_virt(read_only) = 0x5A;
    bumps_stop = false;
    bumps_made = 0;

    kprintf("(uaccess warnings next are expected: the checks run with interrupts off) ");
    /* The read-only page: refused, unchanged. */
    uint64_t flags = irq_save();
    vmm_activate(s);
    int refused = user_fault_in_writable((void *)(TEST_LOWER_VA + PAGE_SIZE), 1);
    int spanning = user_fault_in_writable((void *)(TEST_LOWER_VA + PAGE_SIZE - 1), 2);
    int fine = user_fault_in_writable((void *)TEST_LOWER_VA, PAGE_SIZE);
    vmm_activate(NULL);
    irq_restore(flags);
    KCHECK_EQ(refused, -EFAULT);
    KCHECK_EQ(spanning, -EFAULT);
    KCHECK_EQ(fine, 0);
    KCHECK_EQ(*(volatile uint8_t *)phys_to_virt(read_only), 0x5A);

    /* The race: the check runs flat out while another thread adds. */
    struct thread *t = thread_create("writable bumps", bump_main, NULL);
    KCHECK(t != NULL);
    if (t == NULL)
        goto out;
    /* For 200 ms: it keeps adding (an idle processor steals it from this
     * one's queue with TEST_SMP=4, so the two run side by side). */
    uint64_t checks = 0, end = timer_uptime_ms() + WRITABLE_RUN_MS;
    bool failed = false;
    while (timer_uptime_ms() < end) {
        flags = irq_save();             /* interrupts off for a short burst */
        vmm_activate(s);
        for (int i = 0; i < 2000; i++)
            failed |= user_fault_in_writable((void *)TEST_LOWER_VA, 1) != 0;
        vmm_activate(NULL);
        irq_restore(flags);
        checks += 2000;
        thread_yield();                 /* one processor: let it run too */
    }
    __atomic_store_n(&bumps_stop, true, __ATOMIC_RELEASE);
    thread_join(t);
    KCHECK(!failed);
    KCHECK(checks > 0);
    KCHECK(bumps_made > 0);
    KCHECK_EQ(*bump_word, bumps_made);
out:
    if (s != NULL)
        vmm_space_destroy(s);           /* VMM_SHARED: the pages stay ours */
    if (page != PHYS_NULL)
        pmm_free_page(page);
    if (read_only != PHYS_NULL)
        pmm_free_page(read_only);
}
