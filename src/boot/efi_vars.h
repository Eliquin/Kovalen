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

/*
 * What the firmware answered, as efi_read_secure_boot got it: each
 * GetVariable's status (an EFI status, or EFI_CALL_FAULTED), the size it
 * reported and the variable's first byte; and where it faulted, if it
 * did. efi_secure_boot_decode turns that into *out - pure, so every case
 * is tested without a firmware (K882).
 */
struct efi_secure_boot_answers {
    uint64_t secure_boot_status, setup_status, mok_status;
    uint64_t secure_boot_size, setup_size, mok_size;
    uint8_t  secure_boot, setup_mode, mok_state;
    uint64_t fault_vector, fault_rip;
};
enum secure_boot_state efi_secure_boot_decode(const struct efi_secure_boot_answers *answers,
                                              struct efi_secure_boot *out);

struct boot_efi_region;
struct boot_info;

/* Tests: the identity mapping of firmware regions (efi_vars.c). */
size_t efi_vars_test_map(const struct boot_efi_region *regions, size_t count, bool nx,
                         uint64_t probe, uint64_t *entry);
/* The page-table flags a runtime region is mapped with for the call
 * (`nx`: the CPU has no-execute). Public for the tests. */
uint64_t efi_vars_region_flags(const struct boot_efi_region *r, bool nx);
/* Tests: efi_read_secure_boot with made-up boot information (a damaged
 * map, a system table outside it). */
enum secure_boot_state efi_vars_test_read(const struct boot_info *boot,
                                          struct efi_secure_boot *out);

#endif
