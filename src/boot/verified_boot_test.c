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
#include "arch/x86_64/efi_call.h"
#include "arch/x86_64/cpu.h"
#include "lib/blake2b.h"
#include "lib/string.h"
#include "lib/kprintf.h"
#include "test/ktest.h"

KTEST(verified_boot_list_lookup)
{
    uint8_t abc[BLAKE2B_SIZE], other[BLAKE2B_SIZE];
    blake2b("abc", 3, abc);
    blake2b("abd", 3, other);
    static char list[600];
    char hex[2 * BLAKE2B_SIZE + 1];
    for (int i = 0; i < BLAKE2B_SIZE; i++)
        ksnprintf(hex + 2 * i, 3, "%02x", abc[i]);
    ksnprintf(list, sizeof list,
              "%s  /boot/bin/hello\n"
              "%s  /boot/bin/hello2\n"
              "%.127sz  /boot/bin/damaged\n"
              "%s */boot/res/binary.bmp",          /* b2sum's binary mark, no final \n */
              hex, hex, hex, hex);
    size_t n = strlen(list);
    KCHECK_EQ(verified_boot_lookup(list, n, "/boot/bin/hello", abc), BOOT_LIST_MATCH);
    KCHECK_EQ(verified_boot_lookup(list, n, "/boot/bin/hello", other), BOOT_LIST_MISMATCH);
    KCHECK_EQ(verified_boot_lookup(list, n, "/boot/bin/hello2", abc), BOOT_LIST_MATCH);
    /* A prefix or a longer name is not the same file. */
    KCHECK_EQ(verified_boot_lookup(list, n, "/boot/bin/hell", abc), BOOT_LIST_UNLISTED);
    KCHECK_EQ(verified_boot_lookup(list, n, "/boot/bin/hello3", abc), BOOT_LIST_UNLISTED);
    /* A line that is not hex lists nothing. */
    KCHECK_EQ(verified_boot_lookup(list, n, "/boot/bin/damaged", abc), BOOT_LIST_UNLISTED);
    KCHECK_EQ(verified_boot_lookup(list, n, "/boot/res/binary.bmp", abc), BOOT_LIST_MATCH);
    KCHECK_EQ(verified_boot_lookup(list, 0, "/boot/bin/hello", abc), BOOT_LIST_UNLISTED);
    /* Cut in the middle of the hash: nothing. */
    KCHECK_EQ(verified_boot_lookup(list, 60, "/boot/bin/hello", abc), BOOT_LIST_UNLISTED);
}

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
