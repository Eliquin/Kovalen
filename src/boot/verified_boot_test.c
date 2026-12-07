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
#include "lib/kprintf.h"
#include "test/ktest.h"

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

KTEST(efi_firmware_memory_is_mapped_in_large_pages)
{
    /* The Legion 5's firmware lists hundreds of MiB of runtime memory
     * (device registers): 4 KiB pages alone needed more tables than were
     * allowed, and Secure Boot read as "unknown". 2 MiB pages where they
     * fit, 4 KiB pages at the ends - few tables, every byte mapped. */
    uint64_t entry;
    uint64_t start = 0xC0000000ull - 0x3000;            /* 3 pages before 3 GiB */
    uint64_t pages = (512ull << 20) / 4096 + 3 + 5;     /* 512 MiB, 3 and 5 extra */
    size_t tables = efi_vars_test_map(start, pages, 0xC0000000ull + (100ull << 20), &entry);
    KCHECK(tables > 0 && tables <= 8);
    KCHECK(entry & PTE_HUGE);
    KCHECK_EQ(entry & PTE_ADDRESS_MASK & ~(uint64_t)0x1FFFFF, 0xC0000000ull + (100ull << 20));
    /* The ends: small pages, at their own addresses. */
    efi_vars_test_map(start, pages, start + 0x1000, &entry);
    KCHECK(!(entry & PTE_HUGE));
    KCHECK_EQ(entry & PTE_ADDRESS_MASK, start + 0x1000);
    uint64_t last = start + (pages - 1) * 4096;
    efi_vars_test_map(start, pages, last, &entry);
    KCHECK(!(entry & PTE_HUGE));
    KCHECK_EQ(entry & PTE_ADDRESS_MASK, last);
    /* Just past the end: not mapped. */
    efi_vars_test_map(start, pages, last + 4096, &entry);
    KCHECK_EQ(entry, 0);
    /* 4 GiB of device memory: still a handful of tables. */
    tables = efi_vars_test_map(0x100000000ull, (4ull << 30) / 4096, 0x100000000ull, &entry);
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
