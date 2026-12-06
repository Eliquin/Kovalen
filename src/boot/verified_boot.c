/*
 * verified_boot.c - see verified_boot.h.
 *
 * The list of hashes (/boot/limine/hashes.b2) is written by the build
 * (GNUmakefile, `b2sum` of the kernel and of every file loaded with it,
 * with the paths as on the stick) and loaded by Limine like any other
 * module - with its own hash in limine.conf, so Limine has already
 * refused the boot if it was changed. Here the kernel compares every file
 * it was given with the list once more. That costs a few tens of
 * milliseconds on real hardware and catches what Limine lets through: a
 * hash check answered with "Y" at a `hash_mismatch_panic: no` prompt, or
 * an entry whose hashes were edited away at the boot menu.
 */
#include "boot/verified_boot.h"
#include "boot/boot_info.h"
#include "mm/memory.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"

static struct verified_boot_status status;

const struct verified_boot_status *verified_boot_status(void)
{
    return &status;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

enum boot_list_answer verified_boot_lookup(const char *list, size_t size, const char *path,
                                           const uint8_t hash[BLAKE2B_SIZE])
{
    size_t path_length = strlen(path);
    size_t i = 0;
    while (i < size) {
        size_t start = i;
        while (i < size && list[i] != '\n')
            i++;
        size_t length = i - start;
        const char *line = list + start;
        i++;                                    /* past the '\n' */
        /* "<128 hex>" then "  " (or " *", b2sum's binary mark) then the path. */
        if (length != 2 * BLAKE2B_SIZE + 2 + path_length || line[2 * BLAKE2B_SIZE] != ' ' ||
            (line[2 * BLAKE2B_SIZE + 1] != ' ' && line[2 * BLAKE2B_SIZE + 1] != '*') ||
            memcmp(line + 2 * BLAKE2B_SIZE + 2, path, path_length) != 0)
            continue;
        uint8_t expected[BLAKE2B_SIZE];
        bool valid = true;
        for (size_t b = 0; b < BLAKE2B_SIZE && valid; b++) {
            int hi = hex_value(line[2 * b]), lo = hex_value(line[2 * b + 1]);
            valid = hi >= 0 && lo >= 0;
            expected[b] = (uint8_t)(hi << 4 | lo);
        }
        if (!valid)
            continue;                           /* a damaged line lists nothing */
        return memcmp(expected, hash, BLAKE2B_SIZE) == 0 ? BOOT_LIST_MATCH : BOOT_LIST_MISMATCH;
    }
    return BOOT_LIST_UNLISTED;
}

static void note_problem(const char *path)
{
    if (status.first_problem[0] == '\0')
        strlcpy(status.first_problem, path, sizeof status.first_problem);
}

/* Compare one file; true if it may be used. */
static bool check(const char *list, size_t list_size, const char *path, const void *data,
                  size_t size)
{
    uint8_t hash[BLAKE2B_SIZE];
    blake2b(data, size, hash);
    switch (verified_boot_lookup(list, list_size, path, hash)) {
    case BOOT_LIST_MATCH:
        status.checked++;
        return true;
    case BOOT_LIST_MISMATCH:
        status.checked++;
        status.mismatched++;
        klog_warn("Boot files: %s does NOT match its hash - left out", path);
        break;
    case BOOT_LIST_UNLISTED:
        status.unlisted++;
        klog_warn("Boot files: %s is not in the list of hashes - left out", path);
        break;
    }
    note_problem(path);
    return false;
}

void verified_boot_check_files(void)
{
    const struct boot_info *boot = boot_info();
    const char *list = NULL;
    size_t list_size = 0;
    size_t list_index = 0;
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        if (strcmp(m->folder, VERIFIED_BOOT_LIST_FOLDER) == 0 &&
            strcmp(m->name, VERIFIED_BOOT_LIST_NAME) == 0) {
            list = phys_to_virt(m->physical);
            list_size = m->size;
            list_index = i;
            break;
        }
    }
    if (list == NULL) {
        status.hashes = BOOT_HASH_NONE;
        return;
    }

    char path[sizeof boot->modules[0].folder + sizeof boot->modules[0].name + 8];
    if (boot->kernel_file_size > 0) {
        status.kernel_checked = true;
        check(list, list_size, "/boot/kernel.elf", phys_to_virt(boot->kernel_file_physical),
              boot->kernel_file_size);
    }
    /* Back to front, so taking a module out doesn't move the ones still
     * to be checked. */
    for (size_t i = boot->module_count; i-- > 0;) {
        if (i == list_index)
            continue;
        const struct boot_module *m = &boot->modules[i];
        if (m->folder[0] != '\0')
            ksnprintf(path, sizeof path, "/boot/%s/%s", m->folder, m->name);
        else
            ksnprintf(path, sizeof path, "/boot/%s", m->name);
        if (!check(list, list_size, path, phys_to_virt(m->physical), m->size)) {
            if (i < list_index)
                list_index--;
            boot_info_forget_module(i);
        }
    }
    status.hashes = status.mismatched == 0 && status.unlisted == 0 ? BOOT_HASH_OK
                                                                   : BOOT_HASH_FAILED;
}

void verified_boot_read_secure_boot(void)
{
    efi_read_secure_boot(&status.secure_boot);
}

bool verified_boot_signed_chain(const struct efi_secure_boot *sb)
{
    /* Only what was seen: Secure Boot on, and shim's checks known to be
     * on. Unknown or a failed read is never "checked". */
    return sb->state == SECURE_BOOT_ON && sb->shim_validation == 1;
}

void verified_boot_log(void)
{
    const struct efi_secure_boot *sb = &status.secure_boot;
    switch (sb->state) {
    case SECURE_BOOT_ON:
        klog_ok("Secure Boot: on - the firmware checked the boot loader's signature");
        if (sb->shim_validation == 0)
            klog_warn("Secure Boot: shim's own checks are switched off (MokSBState): "
                      "the boot loader was NOT checked");
        else if (sb->shim_validation < 0)
            klog_warn("Secure Boot: shim's own checks could not be read%s%s - counted as "
                      "NOT checked", sb->problem[0] ? " - " : "", sb->problem);
        break;
    case SECURE_BOOT_OFF:
        klog_info("Secure Boot: off%s%s", sb->problem[0] ? " - " : "", sb->problem);
        break;
    case SECURE_BOOT_SETUP_MODE:
        klog_warn("Secure Boot: off, and the firmware is in setup mode (no platform key): "
                  "nothing is checked");
        break;
    case SECURE_BOOT_NOT_UEFI:
        klog_info("Secure Boot: not available (started by a BIOS)");
        break;
    case SECURE_BOOT_UNKNOWN:
        if (sb->firmware_faulted)
            klog_warn("Secure Boot: unknown - %s", sb->problem);
        else
            klog_info("Secure Boot: unknown - %s", sb->problem);
        break;
    }

    switch (status.hashes) {
    case BOOT_HASH_NONE:
        klog_info("Boot files: not hash-checked (no list of hashes on the boot stick)");
        break;
    case BOOT_HASH_OK:
        klog_ok("Boot files: %u checked against their BLAKE2B hashes, all match", status.checked);
        break;
    case BOOT_HASH_FAILED:
        klog_warn("Boot files: %u of %u did not match their hash and %u were not listed; "
                  "they were left out (first: %s)", status.mismatched, status.checked,
                  status.unlisted, status.first_problem);
        break;
    }

    bool signed_chain = verified_boot_signed_chain(sb);
    if (signed_chain && status.hashes == BOOT_HASH_OK)
        klog_ok("Verified boot: yes - signed boot loader, enrolled config, every file's hash "
                "checked");
    else if (status.hashes == BOOT_HASH_OK)
        klog_info("Verified boot: partly - every file's hash matched, but the boot loader's "
                  "signature was not confirmed checked, so a changed boot loader or config "
                  "would not be noticed");
    else if (status.hashes == BOOT_HASH_FAILED)
        klog_warn("Verified boot: NO - boot files were changed (see above)");
    else
        klog_info("Verified boot: no");
}
