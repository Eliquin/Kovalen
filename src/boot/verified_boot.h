/*
 * verified_boot.h - what the kernel knows about how it was started:
 * Secure Boot (boot/efi_vars.c) and the boot files' BLAKE2B hashes.
 *
 * THE CHAIN (docs/SECURE_BOOT.md, PLAN.md S9)
 *   firmware --signature--> shim --owner's key (MOK)--> Limine
 *   Limine: limine.conf must match the hash enrolled in Limine itself;
 *           every file it loads must match the `#<hash>` in limine.conf.
 *   kernel: checks every file once more against the list of hashes the
 *           bootloader loaded with them (/boot/limine/hashes.b2, itself
 *           listed with its hash in limine.conf), and leaves out any file
 *           that does not match.
 * The kernel can check the files, but not the config or the bootloader
 * itself: that is what Secure Boot is for. So "every file matched" is
 * only proof of an unchanged stick when Secure Boot was on.
 */
#ifndef BOOT_VERIFIED_BOOT_H
#define BOOT_VERIFIED_BOOT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "boot/efi_vars.h"
#include "lib/blake2b.h"

/* Where the list is on the boot stick, as the bootloader names it. */
#define VERIFIED_BOOT_LIST_FOLDER "limine"
#define VERIFIED_BOOT_LIST_NAME   "hashes.b2"

enum boot_hash_state {
    BOOT_HASH_NONE,             /* no list: the files were not hash-checked */
    BOOT_HASH_OK,               /* every file matched its hash             */
    BOOT_HASH_FAILED,           /* a file did not match, or was not listed */
};

struct verified_boot_status {
    struct efi_secure_boot secure_boot;
    enum boot_hash_state hashes;
    uint32_t checked;           /* files whose hash was compared           */
    uint32_t mismatched;        /* ... and did not match (left out)        */
    uint32_t unlisted;          /* files not in the list (left out)        */
    bool     kernel_checked;    /* kernel.elf itself was among them        */
    char     first_problem[64]; /* the first file that failed, its path    */
};

/* Check every boot file against the list. Before pmm_reclaim(): the
 * kernel's own file is in bootloader memory. Files that fail are taken
 * out of the module list, so nothing ever runs or reads them. */
void verified_boot_check_files(void);

/* Ask the firmware about Secure Boot (efi_read_secure_boot). */
void verified_boot_read_secure_boot(void);

/* The boot log lines (after both of the above). */
void verified_boot_log(void);

/* Did firmware and shim check the boot loader's signature? True only when
 * both are KNOWN to have (unknown or a failed read counts as no). */
bool verified_boot_signed_chain(const struct efi_secure_boot *sb);

const struct verified_boot_status *verified_boot_status(void);

/* Look `path` up in a list in b2sum's format ("<128 hex digits>  <path>"
 * per line). For the tests too. */
enum boot_list_answer { BOOT_LIST_MATCH, BOOT_LIST_MISMATCH, BOOT_LIST_UNLISTED };
enum boot_list_answer verified_boot_lookup(const char *list, size_t size, const char *path,
                                           const uint8_t hash[BLAKE2B_SIZE]);

#endif
