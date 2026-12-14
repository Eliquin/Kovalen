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
#include "lib/blake2b.h"
#include "sync/mutex.h"
#include <stdint.h>

static struct verified_boot_status status;

const struct verified_boot_status *verified_boot_status(void)
{
    return &status;
}

/* The list's index (boot/boot_policy.h): no heap yet when the files are
 * checked, so a fixed table - far more lines than a stick has (about 110
 * today); a longer list is damaged, which stops a release boot. */
#define LIST_CAPACITY 1024
static struct boot_list_entry list_table[LIST_CAPACITY];

/* Each module's path is rebuilt as "/boot/<folder>/<name>" into
 * BOOT_PATH_MAX + 1 bytes below (and in the recheck): the longest folder
 * and name boot_info keeps must fit whole, or a file would be looked up -
 * and judged - under a path cut short. 6 + 47 + 1 + 63 = 117. */
_Static_assert(sizeof "/boot/" - 1 + (BOOT_MODULE_FOLDER_MAX - 1) + 1 + (BOOT_MODULE_NAME_MAX - 1)
                   <= BOOT_PATH_MAX,
               "a module's full path would not fit BOOT_PATH_MAX");

/* The files to judge: the kernel's own, then every module but the list. */
static struct boot_file files[BOOT_MAX_MODULES + 1];
static char file_paths[BOOT_MAX_MODULES + 1][BOOT_PATH_MAX + 1];
static size_t file_module[BOOT_MAX_MODULES + 1];   /* its module index; SIZE_MAX: the kernel */

static void note_problem(const char *path)
{
    if (status.first_problem[0] == '\0')
        strlcpy(status.first_problem, path, sizeof status.first_problem);
}

void verified_boot_check_files(void)
{
    const struct boot_info *boot = boot_info();
    enum boot_policy policy = boot_policy_choose(boot_policy_built(), boot->cmdline,
                                                 &status.loosening_ignored);

    const char *list_text = NULL;
    size_t list_size = 0;
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        if (strcmp(m->folder, VERIFIED_BOOT_LIST_FOLDER) == 0 &&
            strcmp(m->name, VERIFIED_BOOT_LIST_NAME) == 0) {
            list_text = phys_to_virt(m->physical);
            list_size = m->size;
            break;
        }
    }
    struct boot_list list;
    boot_list_read(&list, list_text, list_size, list_table, LIST_CAPACITY);
    boot_list_bind(&list, boot_policy_built_list());   /* release kernels only */

    size_t n = 0;
    strlcpy(file_paths[n], "/boot/kernel.elf", sizeof file_paths[n]);
    files[n] = (struct boot_file){
        .path = file_paths[n],
        .data = boot->kernel_file_size > 0 ? phys_to_virt(boot->kernel_file_physical) : NULL,
        .size = boot->kernel_file_size,
    };
    file_module[n++] = SIZE_MAX;
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        if (list_text != NULL && list_text == phys_to_virt(m->physical) &&
            strcmp(m->name, VERIFIED_BOOT_LIST_NAME) == 0)
            continue;                   /* the list: Limine checked it */
        if (m->folder[0] != '\0')
            ksnprintf(file_paths[n], sizeof file_paths[n], "/boot/%s/%s", m->folder, m->name);
        else
            ksnprintf(file_paths[n], sizeof file_paths[n], "/boot/%s", m->name);
        files[n] = (struct boot_file){
            .path = file_paths[n], .data = phys_to_virt(m->physical), .size = m->size,
        };
        file_module[n++] = i;
    }

    struct boot_policy_result *r = &status.policy;
    boot_policy_judge(policy, &list, files, n, r);

    /* Each file left out, logged; then taken out of the module list, back
     * to front so the indices still to come stay valid. A release boot
     * with no usable list leaves out every file: none could be checked. */
    bool unchecked_out = r->policy == BOOT_POLICY_RELEASE && list.state != BOOT_LIST_VALID;
    if (unchecked_out && r->left_out > 0)
        klog_warn("Boot files: all %u left out - none could be checked", r->left_out);
    for (size_t k = n; k-- > 0;) {
        struct boot_file *f = &files[k];
        if (f->outcome == BOOT_FILE_UNCHECKED) {
            if (!unchecked_out || file_module[k] == SIZE_MAX)
                continue;
            boot_info_forget_module(file_module[k]);
            continue;
        }
        if (f->outcome == BOOT_FILE_CHANGED)
            klog_warn("Boot files: %s does NOT match its hash - left out%s", f->path,
                      f->critical ? " (a critical file)" : "");
        else if (f->outcome == BOOT_FILE_UNLISTED && f->data != NULL)
            klog_warn("Boot files: %s is not in the list of hashes - left out%s", f->path,
                      f->critical ? " (a critical file)" : "");
        else
            continue;
        note_problem(f->path);
        if (file_module[k] != SIZE_MAX)
            boot_info_forget_module(file_module[k]);
    }
    /* Critical files the list names that the boot loader did not load. */
    if (list.state == BOOT_LIST_VALID)
        for (size_t k = 0; k < list.count; k++) {
            const struct boot_list_entry *e = &list.entries[k];
            if (e->seen)
                continue;
            char path[BOOT_PATH_MAX + 1];
            memcpy(path, list.text + e->line + 2 * BLAKE2B_SIZE + 2, e->path_length);
            path[e->path_length] = '\0';
            if (boot_policy_class(path) == BOOT_FILE_CRITICAL)
                klog_warn("Boot files: %s is missing - listed, but the boot loader did not "
                          "load it (a critical file)", path);
        }

    status.checked = r->checked;
    status.mismatched = r->changed;
    status.unlisted = r->unlisted;
    status.kernel_checked = r->kernel_checked;
    status.hashes = list.state != BOOT_LIST_VALID                     ? BOOT_HASH_NONE
                  : r->left_out == 0 && r->missing == 0 && !r->fails_closed ? BOOT_HASH_OK
                                                                     : BOOT_HASH_FAILED;
}

/* The recheck reuses the boot's tables (the boot's check is long over). */
static struct mutex recheck_lock = MUTEX_INIT(recheck_lock, "boot files recheck");

void verified_boot_recheck(struct verified_boot_recheck *out,
                           void (*report)(const char *path, enum boot_file_outcome outcome,
                                          bool critical, void *context),
                           void *context)
{
    memset(out, 0, sizeof *out);
    mutex_lock(&recheck_lock);
    const struct boot_info *boot = boot_info();
    const char *list_text = NULL;
    size_t list_size = 0;
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        if (strcmp(m->folder, VERIFIED_BOOT_LIST_FOLDER) == 0 &&
            strcmp(m->name, VERIFIED_BOOT_LIST_NAME) == 0) {
            list_text = phys_to_virt(m->physical);
            list_size = m->size;
            break;
        }
    }
    struct boot_list list;
    boot_list_read(&list, list_text, list_size, list_table, LIST_CAPACITY);
    boot_list_bind(&list, boot_policy_built_list());
    out->list = list.state;
    if (list.state != BOOT_LIST_VALID) {
        mutex_unlock(&recheck_lock);
        return;
    }
    char *path = file_paths[0];             /* one at a time: a scratch path */
    for (size_t i = 0; i < boot->module_count; i++) {
        const struct boot_module *m = &boot->modules[i];
        const char *data = phys_to_virt(m->physical);
        if (data == list_text)
            continue;                       /* the list itself */
        if (m->folder[0] != '\0')
            ksnprintf(path, BOOT_PATH_MAX + 1, "/boot/%s/%s", m->folder, m->name);
        else
            ksnprintf(path, BOOT_PATH_MAX + 1, "/boot/%s", m->name);
        uint8_t hash[BLAKE2B_SIZE];
        blake2b(data, m->size, hash);
        bool critical = boot_policy_class(path) == BOOT_FILE_CRITICAL;
        switch (boot_list_check(&list, path, strlen(path), hash)) {
        case BOOT_LIST_MATCH:
            out->checked++;
            break;
        case BOOT_LIST_MISMATCH:
            out->checked++;
            out->changed++;
            if (report != NULL)
                report(path, BOOT_FILE_CHANGED, critical, context);
            break;
        case BOOT_LIST_UNLISTED:
            out->unlisted++;
            if (report != NULL)
                report(path, BOOT_FILE_UNLISTED, critical, context);
            break;
        }
    }
    /* Listed, but not here. The kernel's own file is given back with the
     * boot loader's memory: it was checked at boot, not now. */
    for (size_t k = 0; k < list.count; k++) {
        const struct boot_list_entry *e = &list.entries[k];
        if (e->seen)
            continue;
        memcpy(path, list.text + e->line + 2 * BLAKE2B_SIZE + 2, e->path_length);
        path[e->path_length] = '\0';
        if (strcmp(path, "/boot/kernel.elf") == 0)
            continue;
        bool critical = boot_policy_class(path) == BOOT_FILE_CRITICAL;
        out->not_loaded++;
        out->critical_not_loaded += critical;
        if (report != NULL)
            report(path, BOOT_FILE_UNCHECKED, critical, context);
    }
    mutex_unlock(&recheck_lock);
}

const char *verified_boot_rescue_reason(void)
{
    return status.policy.verdict == BOOT_VERDICT_RESCUE ? status.policy.reason : NULL;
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

/* The policy line, and what a development build would have done. */
static void log_policy(void)
{
    const struct boot_policy_result *r = &status.policy;
    bool built_release = boot_policy_built() == BOOT_POLICY_RELEASE;
    if (status.loosening_ignored)
        klog_warn("Boot policy: 'bootpolicy=development' ignored - a release build is never "
                  "made looser at the boot menu");
    if (r->policy == BOOT_POLICY_DEVELOPMENT) {
        klog_info("Boot policy: DEVELOPMENT BUILD - a boot file that fails its check is left "
                  "out and the boot goes on (a release build stops at the rescue console when "
                  "a critical file fails)");
        if (r->fails_closed)
            klog_warn("Boot policy: a release build would have stopped at the rescue console "
                      "here: %s", r->reason);
        return;
    }
    const char *how = built_release ? "release" : "release (bootpolicy=release)";
    switch (r->verdict) {
    case BOOT_VERDICT_MET:
        klog_ok("Boot policy: %s - met: every boot file matched its hash", how);
        break;
    case BOOT_VERDICT_DEGRADED:
        klog_warn("Boot policy: %s - met without %u optional file(s), left out (first: %s)",
                  how, r->left_out, r->first_problem);
        break;
    default:
        klog_fail("Boot policy: %s - NOT met: %s. No services start: the rescue console "
                  "opens instead", how, r->reason);
        break;
    }
}

void verified_boot_log(void)
{
    const struct efi_secure_boot *sb = &status.secure_boot;
    /* 1. The firmware's Secure Boot. */
    switch (sb->state) {
    case SECURE_BOOT_ON:
        klog_ok("Secure Boot: on - the firmware checked the boot loader's signature");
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

    /* 2. Shim's own signature checks (only meaningful with Secure Boot on). */
    if (sb->state == SECURE_BOOT_ON) {
        if (sb->shim_validation == 1)
            klog_ok("Shim's checks: on - shim checked Limine's signature with the owner's key");
        else if (sb->shim_validation == 0)
            klog_warn("Shim's checks: switched off (MokSBState): the boot loader was NOT "
                      "checked");
        else
            klog_warn("Shim's checks: could not be read%s%s - counted as NOT checked",
                      sb->problem[0] ? " - " : "", sb->problem);
    } else {
        klog_detail("Shim's checks: not in force (Secure Boot is not on)");
    }

    /* 3. The kernel's own check of the files. */
    const struct boot_policy_result *r = &status.policy;
    switch (r->list) {
    case BOOT_LIST_ABSENT:
        klog_info("Boot files: not hash-checked (no list of hashes on the boot stick)");
        break;
    case BOOT_LIST_EMPTY:
        klog_warn("Boot files: not hash-checked - the list of hashes is empty");
        break;
    case BOOT_LIST_DAMAGED:
    case BOOT_LIST_FOREIGN:
        klog_warn("Boot files: not hash-checked - %s", r->reason);
        break;
    case BOOT_LIST_VALID:
        if (status.hashes == BOOT_HASH_OK)
            klog_ok("Boot files: %u checked against their BLAKE2B hashes, all match",
                    status.checked);
        else
            klog_warn("Boot files: %u checked - %u changed and %u not listed (left out), %u "
                      "critical one(s) missing%s%s", status.checked, status.mismatched,
                      status.unlisted, r->missing,
                      status.first_problem[0] ? "; first left out: " : "",
                      status.first_problem);
        break;
    }

    /* 4. The boot policy. */
    log_policy();

    /* The boot options that weaken a protection: a release kernel ignores
     * each one given, and says so here, once, whatever hardware this is
     * (the code that would have read it may never ask). */
    if (boot_policy_built() == BOOT_POLICY_RELEASE)
        for (size_t i = 0; boot_policy_weakening[i] != NULL; i++)
            (void)boot_weakening_option(boot_policy_weakening[i]);

    /* The summary: was the whole chain checked? */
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

    /* A release stick is meant to run with Secure Boot on (PLAN.md K131):
     * without it, someone at the keyboard who turned it off in the
     * firmware could have started a changed boot loader - say so plainly
     * (the desktop shows the same as a notification). */
    if (boot_policy_built() == BOOT_POLICY_RELEASE && !signed_chain)
        klog_warn("Verified boot: this release stick started without a checked signature "
                  "(Secure Boot %s) - a changed boot loader would not be noticed. Turn "
                  "Secure Boot on (docs/SECURE_BOOT.md)",
                  sb->state == SECURE_BOOT_ON ? "on, but shim's checks not confirmed"
                  : sb->state == SECURE_BOOT_NOT_UEFI ? "not available: started by a BIOS"
                  : sb->state == SECURE_BOOT_UNKNOWN ? "state unknown" : "off");
}

bool boot_weakening_option(const char *word)
{
    bool ignored;
    bool on = boot_policy_takes_weakening(boot_policy_built(), boot_info()->cmdline, word,
                                          &ignored);
    if (!ignored)
        return on;
    /* Said once per option (some are asked for more than once). */
    static uint32_t said;
    uint32_t bit = 0;
    for (size_t i = 0; boot_policy_weakening[i] != NULL && i < 32; i++)
        if (strcmp(boot_policy_weakening[i], word) == 0)
            bit = 1u << i;
    if (bit == 0 || !(__atomic_fetch_or(&said, bit, __ATOMIC_RELAXED) & bit))
        klog_warn("Boot: '%s' ignored - a release build takes no boot option that weakens "
                  "security", word);
    return false;
}

size_t boot_options_in_effect(char *out, size_t size)
{
    return boot_policy_options_in_effect(boot_policy_built(), boot_info()->cmdline, out, size);
}
