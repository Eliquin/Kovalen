/*
 * efi_vars.h - read (never write) the UEFI firmware's Secure Boot state.
 * See efi_vars.c for how a firmware function is called after the boot.
 */
#ifndef BOOT_EFI_VARS_H
#define BOOT_EFI_VARS_H
#include <stddef.h>
#include <stdint.h>

#include <stdbool.h>

enum secure_boot_state {
    SECURE_BOOT_UNKNOWN,        /* could not be read (problem says why)   */
    SECURE_BOOT_NOT_UEFI,       /* started by a BIOS: there is none       */
    SECURE_BOOT_OFF,
    SECURE_BOOT_ON,             /* the firmware checked the boot loader   */
    SECURE_BOOT_SETUP_MODE,     /* off, and no platform key is enrolled   */
};

struct efi_secure_boot {
    enum secure_boot_state state;
    int  setup_mode;            /* 1, 0, or -1 unknown                    */
    int  shim_validation;       /* 0: shim's own checks are switched off
                                 * (MokSBStateRT); 1 on (or no shim); -1
                                 * not known - the read failed. Only 1
                                 * counts as checked                       */
    bool firmware_faulted;      /* the firmware caused an exception       */
    char problem[80];           /* why UNKNOWN (or a note), in words      */
};

/* Ask the firmware (GetVariable "SecureBoot", "SetupMode", shim's
 * "MokSBStateRT"). Once, on the boot processor, with no program running
 * yet; it switches page tables for the moment of the call. */
enum secure_boot_state efi_read_secure_boot(struct efi_secure_boot *out);

/* Tests: the identity mapping of one firmware region (efi_vars.c). */
size_t efi_vars_test_map(uint64_t physical, uint64_t pages, uint64_t probe, uint64_t *entry);

#endif
