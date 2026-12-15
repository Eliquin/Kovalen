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
 *
 * What a boot does when a file fails is the boot policy's to say
 * (boot/boot_policy.h): development builds leave the file out and go on;
 * release builds stop at the rescue console when a critical file fails.
 */
#ifndef BOOT_VERIFIED_BOOT_H
#define BOOT_VERIFIED_BOOT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "boot/efi_vars.h"
#include "lib/blake2b.h"
#include "boot/boot_policy.h"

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
    /* The boot policy's verdict (boot/boot_policy.h). */
    struct boot_policy_result policy;
    bool     loosening_ignored; /* bootpolicy=development on a release build */
};

/* Check every boot file against the list and judge the boot under its
 * policy. Before pmm_reclaim(): the kernel's own file is in bootloader
 * memory. Files that fail are taken out of the module list, so nothing
 * ever runs or reads them. */
void verified_boot_check_files(void);

/* The boot files checked again, now (the rescue console's `bootcheck`):
 * every file the kernel kept, hashed once more against the list it was
 * given. What changed since the boot can only be the copies in memory -
 * the stick itself is not read - so a mismatch means memory that was
 * overwritten (a kernel bug, failing RAM). */
struct verified_boot_recheck {
    enum boot_list_state list;  /* the list, as now read                   */
    uint32_t checked;           /* files hashed                            */
    uint32_t changed;           /* ... whose hash is not the list's        */
    uint32_t unlisted;          /* files the list doesn't name             */
    uint32_t not_loaded;        /* listed files not here (left out at boot,
                                 * or not on this stick)                   */
    uint32_t critical_not_loaded;
};
/* `report` (may be NULL) hears of each file that is not a match:
 * its path, and BOOT_FILE_CHANGED / BOOT_FILE_UNLISTED, or
 * BOOT_FILE_UNCHECKED for a listed file that is not loaded. Sleeps (takes
 * a mutex): not from the boot thread before the scheduler. */
void verified_boot_recheck(struct verified_boot_recheck *out,
                           void (*report)(const char *path, enum boot_file_outcome outcome,
                                          bool critical, void *context),
                           void *context);

/* Ask the firmware about Secure Boot (efi_read_secure_boot). */
void verified_boot_read_secure_boot(void);

/* The boot log lines (after both of the above). */
void verified_boot_log(void);

/* Did firmware and shim check the boot loader's signature? True only when
 * both are KNOWN to have (unknown or a failed read counts as no). */
bool verified_boot_signed_chain(const struct efi_secure_boot *sb);

/*
 * A boot option that weakens security (boot_policy_weakening: iommu=off,
 * iommu=lax, intremap=off, securityk=off, execpolicy=off,
 * reset-root-password, ...): is it on for this boot? Never on a release
 * kernel (said in the log, once per option): typed at the boot menu by
 * whoever sits at the laptop, each would turn a protection off - or be a
 * way to root - without any password. A development kernel takes them as
 * before. The gates nvme=rw, sata=rw and usbdisk=rw are not such options.
 */
bool boot_weakening_option(const char *word);

/* The boot options in effect, as user space is shown them (initk, the
 * System Monitor): the command line without the weakening options a
 * release kernel ignored (boot_policy_options_in_effect). */
size_t boot_options_in_effect(char *out, size_t size);

const struct verified_boot_status *verified_boot_status(void);

/* Why this boot must not start the services (the release policy failed
 * closed), or NULL. The kernel then opens the rescue console with it
 * instead of starting process 1. */
const char *verified_boot_rescue_reason(void);

#endif
