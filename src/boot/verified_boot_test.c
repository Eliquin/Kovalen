/*
 * verified_boot_test.c - tests for boot/verified_boot.c and the firmware
 * call (boot/efi_vars.c, arch/x86_64/efi_call.asm).
 *
 * The test ISO is built like the real one: limine.conf lists every file
 * with its BLAKE2B hash, and /boot/limine/hashes.b2 is loaded with them,
 * so this boot must have found every file matching.
 */
#include <stdint.h>
#include "boot/verified_boot.h"
#include "boot/boot_info.h"
#include "boot/efi_vars.h"
#include "arch/x86_64/paging.h"
#include "arch/x86_64/efi_call.h"
#include "arch/x86_64/cpu.h"
#include "lib/blake2b.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "test/ktest.h"
#include "proc/syscall_hwinfo.h"
#include "abi/hwinfo.h"

KTEST(verified_boot_this_boot)
{
    const struct verified_boot_status *s = verified_boot_status();
    const struct boot_info *boot = boot_info();
    /* make builds the test ISO with the list: every file matched. */
    KCHECK_EQ(s->hashes, BOOT_HASH_OK);
    KCHECK_EQ(s->mismatched, 0u);
    KCHECK_EQ(s->unlisted, 0u);
    KCHECK(s->kernel_checked);
    /* Every module but the list itself, and the kernel. */
    KCHECK_EQ(s->checked, (uint32_t)boot->module_count);
    KCHECK(s->first_problem[0] == '\0');

    /* The Secure Boot answer fits how we were started. */
    if (boot->firmware == BOOT_FIRMWARE_UEFI64) {
        KCHECK(s->secure_boot.state != SECURE_BOOT_NOT_UEFI);
        /* QEMU's OVMF answers; only the boot option may stop the question. */
        if (!boot_cmdline_has("efivars=off"))
            KCHECK(s->secure_boot.state != SECURE_BOOT_UNKNOWN);
    } else {
        KCHECK_EQ(s->secure_boot.state, SECURE_BOOT_NOT_UEFI);
    }
}

/* HWINFO_BOOT_CHECK (`bootcheck`): root's only, and on the test ISO the
 * kept files hash as they did at boot. */
KTEST(hwinfo_boot_check_hashes_again_for_root_only)
{
    struct hwinfo_boot_check *c = kzalloc(sizeof *c);
    KCHECK(c != NULL);
    if (c == NULL)
        return;
    KCHECK_EQ(hwinfo_fill(HWINFO_BOOT_CHECK, 0, false, c), -EPERM);
    KCHECK_EQ(hwinfo_fill(HWINFO_BOOT_CHECK, 0, true, c), 0);
    KCHECK_EQ(c->h.size, (uint32_t)sizeof *c);
    /* A stick with the hash list (a release image) checks again what
     * the boot checked; a test image may have none, and then says so. */
    const struct verified_boot_status *s = verified_boot_status();
    if (s->hashes == BOOT_HASH_NONE) {
        KCHECK(c->list == HWINFO_BOOT_LIST_ABSENT || c->list == HWINFO_BOOT_LIST_EMPTY);
        KCHECK_EQ(c->changed, 0u);
    } else {
        KCHECK_EQ(c->list, HWINFO_BOOT_LIST_VALID);
        /* What the boot hashed, less kernel.elf (its file is not kept
         * once the kernel runs) and the files it left out (forgotten). */
        uint32_t kept = s->checked - s->mismatched - (s->kernel_checked ? 1u : 0u);
        KCHECK_EQ(c->checked, kept);
        KCHECK_EQ(c->changed, 0u);
        KCHECK_EQ(c->unlisted, 0u);
    }
    KCHECK_EQ(c->critical_not_loaded, 0u);
    KCHECK(c->policy_reason[sizeof c->policy_reason - 1] == '\0');
    for (uint32_t i = 0; i < c->reported && i < HWINFO_BOOT_CHECK_FILES; i++)
        KCHECK(c->files[i].outcome >= HWINFO_BOOT_FILE_CHANGED &&
               c->files[i].outcome <= HWINFO_BOOT_FILE_NOT_LOADED);
    kfree(c);
}

/* Firmware-style functions for the thunk: the Microsoft convention. */
__attribute__((ms_abi)) static uint64_t weigh(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                              uint64_t e)
{
    return a + 2 * b + 3 * c + 4 * d + 5 * e;
}

__attribute__((ms_abi)) static uint64_t crash(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                                              uint64_t e)
{
    (void)a; (void)b; (void)c; (void)d; (void)e;
    /* A non-canonical address: a general protection fault. */
    return *(volatile uint64_t *)0x8000000000000000ull;
}

KTEST(efi_call_thunk_and_recovery)
{
    uint64_t flags = irq_save();
    /* The arguments arrive where the Microsoft convention puts them. */
    efi_call_active = true;
    uint64_t r = efi_call_guarded((uint64_t)weigh, 1, 10, 100, 1000, 10000);
    efi_call_active = false;
    KCHECK_EQ(r, 1u + 20 + 300 + 4000 + 50000);

    /* A fault inside "the firmware" comes back as EFI_CALL_FAULTED, with
     * the registers and stack of the caller intact. */
    volatile uint64_t canary = 0x1234567890abcdefull;
    efi_call_active = true;
    r = efi_call_guarded((uint64_t)crash, 1, 2, 3, 4, 5);
    bool still_active = efi_call_active;
    efi_call_active = false;
    irq_restore(flags);
    KCHECK_EQ(r, EFI_CALL_FAULTED);
    KCHECK(!still_active);
    KCHECK_EQ(efi_call_fault_vector, 13u);
    KCHECK_EQ(canary, 0x1234567890abcdefull);

    /* Without a call running, nothing is recovered (a real kernel fault
     * still panics): the handler's first question says no. */
    KCHECK(!efi_call_active);
}

/* One runtime region of device registers (as the Legion's are), mapped. */
static size_t map_one(uint64_t physical, uint64_t pages, uint64_t probe, uint64_t *entry)
{
    struct boot_efi_region r = { .physical = physical, .pages = pages, .type = 11,
                                 .attribute = 1ull << 63 };
    return efi_vars_test_map(&r, 1, false, probe, entry);
}

KTEST(efi_firmware_memory_is_mapped_in_large_pages)
{
    /* The Legion 5's firmware lists hundreds of MiB of runtime memory
     * (device registers): 4 KiB pages alone needed more tables than were
     * allowed, and Secure Boot read as "unknown". 2 MiB pages where they
     * fit, 4 KiB pages at the ends - few tables, every byte mapped. */
    uint64_t entry;
    uint64_t start = 0xC0000000ull - 0x3000;            /* 3 pages before 3 GiB */
    uint64_t pages = (512ull << 20) / 4096 + 3 + 5;     /* 512 MiB, 3 and 5 extra */
    size_t tables = map_one(start, pages, 0xC0000000ull + (100ull << 20), &entry);
    KCHECK(tables > 0 && tables <= 8);
    KCHECK(entry & PTE_HUGE);
    KCHECK_EQ(entry & PTE_ADDRESS_MASK & ~(uint64_t)0x1FFFFF, 0xC0000000ull + (100ull << 20));
    /* The ends: small pages, at their own addresses. */
    map_one(start, pages, start + 0x1000, &entry);
    KCHECK(!(entry & PTE_HUGE));
    KCHECK_EQ(entry & PTE_ADDRESS_MASK, start + 0x1000);
    uint64_t last = start + (pages - 1) * 4096;
    map_one(start, pages, last, &entry);
    KCHECK(!(entry & PTE_HUGE));
    KCHECK_EQ(entry & PTE_ADDRESS_MASK, last);
    /* Just past the end: not mapped. */
    map_one(start, pages, last + 4096, &entry);
    KCHECK_EQ(entry, 0);
    /* 4 GiB of device memory: still a handful of tables. */
    tables = map_one(0x100000000ull, (4ull << 30) / 4096, 0x100000000ull, &entry);
    KCHECK(tables > 0 && tables <= 8);
}

/* A file Limine checked by its hash is loaded into memory Limine calls
 * reclaimable (Limine 9). boot_info must have cut every module out of the
 * memory given back after the boot - else programs are overwritten once
 * that memory is used again (this happened: every program after a while
 * was "not a valid program"). */
KTEST(module_memory_is_never_given_back)
{
    const struct boot_info *boot = boot_info();
    KCHECK(boot->module_count > 0);
    for (size_t m = 0; m < boot->module_count; m++) {
        uint64_t start = boot->modules[m].physical;
        uint64_t end = start + boot->modules[m].size;
        for (size_t i = 0; i < boot->memory_count; i++) {
            const struct boot_memory_region *r = &boot->memory[i];
            if (r->type != BOOT_MEMORY_USABLE && r->type != BOOT_MEMORY_BOOTLOADER_RECLAIMABLE)
                continue;
            bool overlaps = start < r->base + r->length && r->base < end;
            if (overlaps)
                kprintf("module %s/%s [%lx-%lx) in freed memory [%lx-%lx)\n",
                        boot->modules[m].folder, boot->modules[m].name, start, end, r->base,
                        r->base + r->length);
            KCHECK(!overlaps);
        }
    }
}

KTEST(secure_boot_unknown_never_counts_as_checked)
{
    struct efi_secure_boot sb;
    memset(&sb, 0, sizeof sb);
    sb.state = SECURE_BOOT_ON;
    sb.shim_validation = 1;
    KCHECK(verified_boot_signed_chain(&sb));
    sb.shim_validation = 0;                 /* mokutil --disable-validation */
    KCHECK(!verified_boot_signed_chain(&sb));
    sb.shim_validation = -1;                /* the read failed */
    KCHECK(!verified_boot_signed_chain(&sb));
    sb.firmware_faulted = true;
    KCHECK(!verified_boot_signed_chain(&sb));
    sb.shim_validation = 1;
    for (int s = SECURE_BOOT_UNKNOWN; s <= SECURE_BOOT_SETUP_MODE; s++) {
        sb.state = (enum secure_boot_state)s;
        KCHECK_EQ(verified_boot_signed_chain(&sb), s == SECURE_BOOT_ON);
    }
}

/* K882: the firmware's answers in words (efi_secure_boot_decode), every
 * case without a firmware. */
#define EFI_OK        0ull
#define EFI_ABSENT    0x800000000000000Eull         /* EFI_NOT_FOUND */
#define EFI_TOO_SMALL 0x8000000000000005ull         /* EFI_BUFFER_TOO_SMALL */
#define EFI_FAULT     0xFFFFFFFFFFFFFFFFull         /* EFI_CALL_FAULTED */

static struct efi_secure_boot_answers answers(uint64_t sb_status, uint8_t sb,
                                              uint64_t setup_status, uint8_t setup,
                                              uint64_t mok_status, uint8_t mok)
{
    struct efi_secure_boot_answers a = {
        .secure_boot_status = sb_status, .setup_status = setup_status, .mok_status = mok_status,
        .secure_boot_size = 1, .setup_size = 1, .mok_size = 1,
        .secure_boot = sb, .setup_mode = setup, .mok_state = mok,
        .fault_vector = 14, .fault_rip = 0x1234,
    };
    return a;
}

KTEST(efi_secure_boot_answers_decode_every_case)
{
    struct efi_secure_boot sb;
    struct efi_secure_boot_answers a;
    /* On, shim's checks on (MokSBStateRT absent): the checked chain. */
    a = answers(EFI_OK, 1, EFI_OK, 0, EFI_ABSENT, 0);
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_ON);
    KCHECK_EQ(sb.shim_validation, 1);
    KCHECK_EQ(sb.setup_mode, 0);
    KCHECK(!sb.firmware_faulted);
    KCHECK(verified_boot_signed_chain(&sb));
    /* mokutil --disable-validation: MokSBStateRT = 1. */
    a = answers(EFI_OK, 1, EFI_OK, 0, EFI_OK, 1);
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_ON);
    KCHECK_EQ(sb.shim_validation, 0);
    KCHECK(!verified_boot_signed_chain(&sb));
    a = answers(EFI_OK, 1, EFI_OK, 0, EFI_OK, 0);           /* present, 0: on */
    efi_secure_boot_decode(&a, &sb);
    KCHECK_EQ(sb.shim_validation, 1);
    /* MokSBStateRT empty, refused, or the firmware faulted on it: not
     * known, never counted as checked. */
    a = answers(EFI_OK, 1, EFI_OK, 0, EFI_OK, 0);
    a.mok_size = 0;
    efi_secure_boot_decode(&a, &sb);
    KCHECK_EQ(sb.shim_validation, -1);
    KCHECK(!verified_boot_signed_chain(&sb));
    a = answers(EFI_OK, 1, EFI_OK, 0, EFI_TOO_SMALL, 0);
    efi_secure_boot_decode(&a, &sb);
    KCHECK_EQ(sb.shim_validation, -1);
    a = answers(EFI_OK, 1, EFI_OK, 0, EFI_FAULT, 0);
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_ON);
    KCHECK(sb.firmware_faulted);
    KCHECK_EQ(sb.shim_validation, -1);
    KCHECK(strstr(sb.problem, "exception 14") != NULL);
    KCHECK(!verified_boot_signed_chain(&sb));
    /* Off; off in setup mode. */
    a = answers(EFI_OK, 0, EFI_OK, 0, EFI_ABSENT, 0);
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_OFF);
    a = answers(EFI_OK, 0, EFI_OK, 1, EFI_ABSENT, 0);
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_SETUP_MODE);
    KCHECK_EQ(sb.setup_mode, 1);
    /* A SetupMode of the wrong size is not known: plain off. */
    a = answers(EFI_OK, 0, EFI_OK, 1, EFI_ABSENT, 0);
    a.setup_size = 2;
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_OFF);
    KCHECK_EQ(sb.setup_mode, -1);
    /* No SecureBoot variable at all: a firmware without it, off. */
    a = answers(EFI_ABSENT, 0, EFI_ABSENT, 0, EFI_ABSENT, 0);
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_OFF);
    KCHECK(strstr(sb.problem, "no Secure Boot") != NULL);
    /* SecureBoot of the wrong size, another status, or a fault on it:
     * unknown - never on, whatever its byte says. */
    a = answers(EFI_OK, 1, EFI_OK, 0, EFI_ABSENT, 0);
    a.secure_boot_size = 8;
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_UNKNOWN);
    KCHECK(strstr(sb.problem, "8 bytes") != NULL);
    a = answers(EFI_TOO_SMALL, 1, EFI_OK, 0, EFI_ABSENT, 0);
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_UNKNOWN);
    KCHECK(strstr(sb.problem, "0x8000000000000005") != NULL);
    a = answers(EFI_FAULT, 1, EFI_FAULT, 0, EFI_FAULT, 0);
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_UNKNOWN);
    KCHECK(sb.firmware_faulted);
    KCHECK_EQ(sb.shim_validation, -1);
    KCHECK(!verified_boot_signed_chain(&sb));
    /* Decoding starts from nothing: a struct full of stale values. */
    memset(&sb, 0x7f, sizeof sb);
    a = answers(EFI_OK, 0, EFI_FAULT, 0, EFI_FAULT, 0);
    KCHECK_EQ(efi_secure_boot_decode(&a, &sb), SECURE_BOOT_OFF);
    KCHECK_EQ(sb.setup_mode, -1);
    KCHECK_EQ(sb.shim_validation, -1);
    KCHECK(sb.firmware_faulted);
}

/* ------------------------------------------- the firmware's regions -- */

#define EFI_TYPE_RESERVED  0u
#define EFI_TYPE_RT_CODE   5u
#define EFI_TYPE_RT_DATA   6u
#define EFI_TYPE_MMIO      11u
#define EFI_ATTR_RUNTIME   (1ull << 63)
#define EFI_ATTR_UC        1ull

/* Runtime data and device registers are mapped not executable (when the
 * CPU has NX); runtime code, and types whose use isn't known, stay
 * executable; uncached where the firmware says so. */
KTEST(efi_runtime_data_and_devices_are_mapped_not_executable)
{
    struct boot_efi_region code = { 0x1000, 1, EFI_ATTR_RUNTIME, EFI_TYPE_RT_CODE };
    struct boot_efi_region data = { 0x2000, 1, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA };
    struct boot_efi_region mmio = { 0x3000, 1, EFI_ATTR_RUNTIME | EFI_ATTR_UC, EFI_TYPE_MMIO };
    struct boot_efi_region other = { 0x4000, 1, EFI_ATTR_RUNTIME, EFI_TYPE_RESERVED };
    struct boot_efi_region code_uc = { 0x5000, 1, EFI_ATTR_RUNTIME | EFI_ATTR_UC,
                                       EFI_TYPE_RT_CODE };
    KCHECK(!(efi_vars_region_flags(&code, true) & PTE_NX));
    KCHECK(efi_vars_region_flags(&data, true) & PTE_NX);
    KCHECK(efi_vars_region_flags(&mmio, true) & PTE_NX);
    KCHECK(efi_vars_region_flags(&mmio, true) & PTE_PCD);
    KCHECK(!(efi_vars_region_flags(&other, true) & PTE_NX));
    KCHECK(!(efi_vars_region_flags(&code_uc, true) & PTE_NX));
    KCHECK(efi_vars_region_flags(&code_uc, true) & PTE_PCD);
    /* Without NX in the CPU the bit is never set (it would be reserved). */
    KCHECK(!(efi_vars_region_flags(&data, false) & PTE_NX));
    KCHECK(!(efi_vars_region_flags(&mmio, false) & PTE_NX));
    /* Every region stays present and writable (firmware writes its own). */
    KCHECK(efi_vars_region_flags(&code, true) & PTE_WRITABLE);
    KCHECK(efi_vars_region_flags(&data, true) & PTE_PRESENT);

    /* Mapped: the leaf entries carry it, 4 KiB and 2 MiB alike. */
    uint64_t entry;
    KCHECK(efi_vars_test_map(&data, 1, true, 0x2000, &entry) > 0);
    KCHECK((entry & PTE_NX) && (entry & PTE_PRESENT));
    KCHECK(efi_vars_test_map(&code, 1, true, 0x1000, &entry) > 0);
    KCHECK(!(entry & PTE_NX) && (entry & PTE_PRESENT));
    struct boot_efi_region big = { 0x40000000ull, 1024, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA };
    KCHECK(efi_vars_test_map(&big, 1, true, 0x40000000ull + 0x200000, &entry) > 0);
    KCHECK((entry & PTE_HUGE) && (entry & PTE_NX));
}

/* Two regions the firmware reports overlapping: a page both cover stays
 * executable if either is code - whichever comes first - so the firmware's
 * code never faults for a data region listed over it. */
KTEST(efi_overlapping_regions_keep_code_executable)
{
    uint64_t entry;
    struct boot_efi_region pairs[2][2] = {
        { { 0x10000, 4, EFI_ATTR_RUNTIME, EFI_TYPE_RT_CODE },
          { 0x12000, 4, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA } },
        { { 0x12000, 4, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA },
          { 0x10000, 4, EFI_ATTR_RUNTIME, EFI_TYPE_RT_CODE } },
    };
    for (int k = 0; k < 2; k++) {
        KCHECK(efi_vars_test_map(pairs[k], 2, true, 0x13000, &entry) > 0);   /* shared */
        KCHECK((entry & PTE_PRESENT) && !(entry & PTE_NX));
        KCHECK(efi_vars_test_map(pairs[k], 2, true, 0x15000, &entry) > 0);   /* data only */
        KCHECK((entry & PTE_PRESENT) && (entry & PTE_NX));
    }
    /* A 2 MiB data page with a code page listed inside it. */
    struct boot_efi_region huge[2] = {
        { 0x40000000ull, 512, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA },
        { 0x40001000ull, 1, EFI_ATTR_RUNTIME, EFI_TYPE_RT_CODE },
    };
    KCHECK(efi_vars_test_map(huge, 2, true, 0x40001000ull, &entry) > 0);
    KCHECK((entry & PTE_HUGE) && !(entry & PTE_NX));
}

/* A made-up boot: UEFI, the given regions (as boot_info would hold
 * them), the system table at `system_table`. */
static struct boot_info *fake_boot(const struct boot_efi_region *regions, size_t count,
                                   uint64_t system_table)
{
    struct boot_info *b = kzalloc(sizeof *b);
    if (b == NULL)
        return NULL;
    b->firmware = BOOT_FIRMWARE_UEFI64;
    b->efi_system_table_physical = system_table;
    for (size_t i = 0; i < count && i < BOOT_MAX_EFI_RUNTIME; i++)
        b->efi_runtime[b->efi_runtime_count++] = regions[i];
    return b;
}

/* A damaged map never crashes and never calls the firmware: the answer is
 * "unknown", with why. The regions here bypass boot_info's own checks
 * (as if they had been changed after it), so efi_vars.c's are tried. */
KTEST(efi_secure_boot_with_a_damaged_map_is_unknown)
{
    struct efi_secure_boot sb;
    phys_addr_t page = pmm_alloc_page_zeroed();      /* a "system table" of zeros */
    KCHECK(page != PHYS_NULL);
    if (page == PHYS_NULL)
        return;

    /* 1. Pages that overflow: never added up or mapped; the system table
     *    is then in no usable region. */
    struct boot_efi_region overflow[3] = {
        { page, 1ull << 62, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA },
        { page, 1ull << 62, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA },
        { page, UINT64_MAX / 4096 + 1, EFI_ATTR_RUNTIME, EFI_TYPE_RT_CODE },
    };
    struct boot_info *b = fake_boot(overflow, 3, page);
    KCHECK(b != NULL);
    if (b == NULL) {
        pmm_free_page(page);
        return;
    }
    KCHECK_EQ(efi_vars_test_read(b, &sb), SECURE_BOOT_UNKNOWN);
    KCHECK(strstr(sb.problem, "outside the firmware's memory") != NULL);
    KCHECK(!sb.firmware_faulted);
    kfree(b);

    /* 2. Unaligned, and past the physical address space. */
    struct boot_efi_region odd[2] = {
        { page + 8, 1, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA },
        { (1ull << 52) - 4096, 2, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA },
    };
    b = fake_boot(odd, 2, page + 8);
    KCHECK(b != NULL);
    if (b != NULL) {
        KCHECK_EQ(efi_vars_test_read(b, &sb), SECURE_BOOT_UNKNOWN);
        KCHECK(strstr(sb.problem, "outside the firmware's memory") != NULL);
        kfree(b);
    }

    /* 3. Valid regions, but more than can be mapped: refused before any
     *    table is made (the sum is checked, not wrapped). */
    struct boot_efi_region large[3] = {
        { page, 1, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA },
        { 1ull << 40, 10ull << 20, EFI_ATTR_RUNTIME, EFI_TYPE_MMIO },     /* 40 GiB */
        { 1ull << 41, 10ull << 20, EFI_ATTR_RUNTIME, EFI_TYPE_MMIO },     /* 40 GiB */
    };
    b = fake_boot(large, 3, page);
    KCHECK(b != NULL);
    if (b != NULL) {
        KCHECK_EQ(efi_vars_test_read(b, &sb), SECURE_BOOT_UNKNOWN);
        KCHECK(strstr(sb.problem, "too large") != NULL);
        kfree(b);
    }

    /* 4. A usable map whose system table is not one: mapped, read with
     *    the temporary tables, refused by its signature - no call. */
    struct boot_efi_region one[2] = {
        { page, 1, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA },
        { 0x1000, UINT64_MAX / 2, EFI_ATTR_RUNTIME, EFI_TYPE_RT_DATA },     /* skipped */
    };
    b = fake_boot(one, 2, page);
    KCHECK(b != NULL);
    if (b != NULL) {
        KCHECK_EQ(efi_vars_test_read(b, &sb), SECURE_BOOT_UNKNOWN);
        KCHECK(strstr(sb.problem, "signature is wrong") != NULL);
        KCHECK(!sb.firmware_faulted);
        /* No regions at all; not UEFI; asked not to. */
        b->efi_runtime_count = 0;
        KCHECK_EQ(efi_vars_test_read(b, &sb), SECURE_BOOT_UNKNOWN);
        b->efi_runtime_count = 1;
        strlcpy(b->cmdline, "quiet efivars=off", sizeof b->cmdline);
        KCHECK_EQ(efi_vars_test_read(b, &sb), SECURE_BOOT_UNKNOWN);
        KCHECK(strstr(sb.problem, "efivars=off") != NULL);
        b->firmware = BOOT_FIRMWARE_BIOS;
        KCHECK_EQ(efi_vars_test_read(b, &sb), SECURE_BOOT_NOT_UEFI);
        kfree(b);
    }
    pmm_free_page(page);
}
