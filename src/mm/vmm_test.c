/*
 * vmm_test.c - tests for the virtual memory manager.
 *
 * Several tests PROVE that protections work by attempting forbidden
 * accesses with the fault-safe probes (arch/x86_64/probe.asm): a write to
 * read-only memory must FAIL with -EFAULT, not silently succeed.
 */
#include <stdint.h>
#include "mm/vmm.h"
#include "mm/pmm.h"
#include "mm/memory.h"
#include "arch/x86_64/probe.h"
#include "arch/x86_64/user_mode.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"

extern const char __kernel_text_start[], __kernel_rodata_start[], __kernel_data_start[];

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
    KCHECK_EQ(probe_read_u64((void *)TEST_LOWER_VA, &value), -EFAULT);  /* user half */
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
        KCHECK_EQ(probe_write_u64((void *)TEST_LOWER_VA, 1), -EFAULT);
    user_access_begin();
    int written = probe_write_u64((void *)TEST_LOWER_VA, 0xFEEDFACE);
    user_access_end();
    KCHECK_EQ(written, 0);
    KCHECK_EQ(*(uint64_t *)phys_to_virt(page), 0xFEEDFACE);   /* same RAM */

    /* Mapping the same address twice is refused. */
    KCHECK_EQ(vmm_map_page(k, TEST_LOWER_VA, page, VMM_WRITE | VMM_USER), -EEXIST);

    phys_addr_t old;
    KCHECK_EQ(vmm_unmap_page(k, TEST_LOWER_VA, &old), 0);
    KCHECK_EQ(old, page);
    uint64_t value;
    user_access_begin();
    int read = probe_read_u64((void *)TEST_LOWER_VA, &value);
    user_access_end();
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
    vmm_free(mem, 4);
    KCHECK_EQ(probe_read_u64(mem, &value), -EFAULT);   /* gone */
    KCHECK_EQ(free_pages_now(), before);
}

KTEST(vmm_alloc_rejects_impossible_sizes)
{
    KCHECK(vmm_alloc(0, VMM_WRITE) == NULL);
    KCHECK(vmm_alloc((size_t)1 << 40, VMM_WRITE) == NULL);
    KCHECK(vmm_alloc(1, VMM_WRITE | VMM_USER) == NULL);
}

KTEST(vmm_alloc_rolls_back_when_memory_runs_out)
{
    /* Use up almost all RAM, keep 8 pages free, then ask vmm_alloc for 64.
     * It must fail AND give back the pages it had already taken. */
    struct vmm_stats vbefore, vafter;
    vmm_get_stats(&vbefore);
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

    void *mem = vmm_alloc(64, VMM_WRITE);
    uint64_t free_after_fail = free_pages_now();
    vmm_get_stats(&vafter);

    while (list != PHYS_NULL) {
        phys_addr_t next = *(phys_addr_t *)phys_to_virt(list);
        pmm_free_page(list);
        list = next;
    }

    KCHECK(mem == NULL);
    /* Allowed difference: page tables created on the way stay allocated
     * (kernel-half tables are kept), so at most a few pages. */
    KCHECK(free_low - free_after_fail <= 2);
    KCHECK_EQ(vafter.kva_used_pages, vbefore.kva_used_pages);
    KCHECK_EQ(vafter.kva_allocations, vbefore.kva_allocations);
    KCHECK(free_pages_now() + 2 >= free_before);
}
