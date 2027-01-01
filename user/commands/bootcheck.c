/*
 * bootcheck - the boot files' hashes: what the boot found, and the files
 * the kernel kept hashed again now (G8d stage 4: the kernel shell's
 * `bootcheck`, as a program; HWINFO_SYSTEM and HWINFO_BOOT_CHECK).
 *
 * Root only: hashing every kept file costs a moment, so the kernel gives
 * it only to root (and never to an agent). Only the copies in memory are
 * hashed - the stick is not read again, and the kernel's own image is not
 * (the firmware and Limine checked it) - so a file that changed now means
 * memory that was overwritten (a kernel bug, failing RAM).
 */
#include "command.h"
#include "lib/errno.h"

static struct command c = {
    .name = "bootcheck",
    .group = HELP_GROUP_SECURITY,
    .usage = "bootcheck",
    .about = "Shows how the boot files' hashes were checked at boot, and hashes the files\n"
             "the kernel kept again now. Root only.",
    .options = COMMAND_JSON,
};

static const char *policy_name(uint32_t p)
{
    return p == HWINFO_BOOT_POLICY_RELEASE ? "release"
         : p == HWINFO_BOOT_POLICY_DEVELOPMENT ? "development" : "unknown";
}

static const char *verdict_words(uint32_t v)
{
    switch (v) {
    case HWINFO_BOOT_VERDICT_MET:       return "met: every boot file matched its hash";
    case HWINFO_BOOT_VERDICT_DEGRADED:  return "met without some optional files (left out)";
    case HWINFO_BOOT_VERDICT_UNCHECKED: return "not checked: no usable list of hashes";
    case HWINFO_BOOT_VERDICT_RESCUE:    return "NOT met: the services were not started";
    }
    return "not known";
}

static const char *list_words(uint32_t list)
{
    switch (list) {
    case HWINFO_BOOT_LIST_ABSENT:  return "no list of hashes was loaded - nothing to check against";
    case HWINFO_BOOT_LIST_EMPTY:   return "the list of hashes is empty - nothing to check against";
    case HWINFO_BOOT_LIST_DAMAGED: return "the list of hashes is damaged - nothing to check against";
    case HWINFO_BOOT_LIST_FOREIGN: return "the list of hashes is not the one this kernel was built "
                                          "with";
    }
    return NULL;
}

static const char *file_words(uint32_t outcome)
{
    return outcome == HWINFO_BOOT_FILE_CHANGED  ? "does NOT match its hash"
         : outcome == HWINFO_BOOT_FILE_UNLISTED ? "is not in the list"
                                                : "is listed, but not loaded";
}

static int selftest(void)
{
    int failures = 0;
    char out[4096];
    struct account_entry me;
    bool root = identity(&me) == 0 && me.uid == 0;
    const char *plain[] = { "bootcheck" };
    int r = command_run_capture(plain, 1, out, sizeof out);
    COMMAND_CHECK(failures, root ? (r == 0 && command_contains(out, "At boot (") &&
                                    command_contains(out, "Now: "))
                                 : (r == 1 && command_contains(out, "only root")),
                  "the report (root), or the refusal");
    if (root) {
        const char *json[] = { "bootcheck", "--json" };
        COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                                command_contains(out, "\"now\":{\"list\":\"") &&
                                command_contains(out, "\"changed\":0"),
                      "--json, nothing changed in memory");
    }
    const char *extra[] = { "bootcheck", "now" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2, "usage");
    printf("bootcheck selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

static const char *list_name(uint32_t list)
{
    static const char *names[] = { "absent", "empty", "damaged", "foreign", "valid" };
    return list <= HWINFO_BOOT_LIST_VALID ? names[list] : "unknown";
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc != 1)
        return command_usage(&c, "bootcheck takes no arguments");
    static struct hwinfo_system sys;
    static struct hwinfo_boot_check now;
    long err = hwinfo(HWINFO_BOOT_CHECK, &now, sizeof now, 0);
    if (err == -EPERM) {
        command_error(&c, (int)err, "only root may hash the boot files again ('sudo bootcheck')");
        return command_end(&c);
    }
    if (err == -EACCES) {
        command_error(&c, (int)err, "an agent may not run bootcheck");
        return command_end(&c);
    }
    if (err < 0 || (size_t)err < sizeof now) {
        command_error(&c, err < 0 ? (int)err : -ENOSYS,
                      "can't hash the boot files again (this kernel doesn't offer it)");
        return command_end(&c);
    }
    err = hwinfo(HWINFO_SYSTEM, &sys, sizeof sys, 0);
    bool have_boot = err >= (long)HWINFO_SYSTEM_V2_SIZE && sys.h.version >= 2;
    uint32_t shown = now.reported < HWINFO_BOOT_CHECK_FILES ? now.reported
                                                            : HWINFO_BOOT_CHECK_FILES;
    if (c.json) {
        if (have_boot) {
            json_object(&c, "boot");
            json_string(&c, "built", policy_name(sys.boot_policy_built));
            json_string(&c, "policy", policy_name(sys.boot_policy));
            json_string(&c, "verdict", verdict_words(sys.boot_policy_verdict));
            json_uint(&c, "checked", sys.boot_files_checked);
            json_uint(&c, "changed", sys.boot_files_mismatched);
            json_uint(&c, "unlisted", sys.boot_files_unlisted);
            json_uint(&c, "critical_missing", sys.boot_files_missing);
            json_string(&c, "first_left_out", sys.boot_first_problem);
            json_end_object(&c);
        }
        json_object(&c, "now");
        json_string(&c, "list", list_name(now.list));
        json_uint(&c, "checked", now.checked);
        json_uint(&c, "changed", now.changed);
        json_uint(&c, "unlisted", now.unlisted);
        json_uint(&c, "not_loaded", now.not_loaded);
        json_uint(&c, "critical_not_loaded", now.critical_not_loaded);
        json_array(&c, "files");
        for (uint32_t i = 0; i < shown; i++) {
            json_object(&c, NULL);
            json_string(&c, "path", now.files[i].path);
            json_string(&c, "outcome", file_words(now.files[i].outcome));
            json_bool(&c, "critical", now.files[i].critical != 0);
            json_end_object(&c);
        }
        json_end_array(&c);
        json_uint(&c, "files_not_named", now.reported - shown);
        json_end_object(&c);
        return command_end(&c);
    }
    /* 1. What the boot found (its log has every line: 'log problems'). */
    if (have_boot) {
        command_print(&c, "At boot (%s build, policy %s): %s\n",
                      policy_name(sys.boot_policy_built), policy_name(sys.boot_policy),
                      verdict_words(sys.boot_policy_verdict));
        command_print(&c, "  %u file(s) checked, %u changed, %u not listed, %u critical "
                      "missing\n", sys.boot_files_checked, sys.boot_files_mismatched,
                      sys.boot_files_unlisted, sys.boot_files_missing);
        if (now.fails_closed && now.policy_reason[0] != '\0')
            command_print(&c, "  %s: %s\n", sys.boot_policy == HWINFO_BOOT_POLICY_RELEASE
                          ? "Why" : "A release build would have stopped", now.policy_reason);
        if (sys.boot_first_problem[0] != '\0')
            command_print(&c, "  First file left out: %s\n", sys.boot_first_problem);
    } else {
        command_print(&c, "At boot: this kernel doesn't report it\n");
    }
    /* 2. The files the kernel kept, hashed again. */
    command_print(&c, "Now: the boot files in memory, hashed again.\n"
                  "  (Only the copies the kernel kept: the stick is not read again, and the "
                  "kernel's own image is not hashed again - the firmware and Limine checked "
                  "it.)\n");
    const char *problem = list_words(now.list);
    if (problem != NULL) {
        command_print(&c, "Now: %s.\n", problem);
        return command_end(&c);
    }
    for (uint32_t i = 0; i < shown; i++)
        command_print(&c, "  %s %s%s\n", now.files[i].path, file_words(now.files[i].outcome),
                      now.files[i].critical ? " (a critical file)" : "");
    if (now.reported > shown)
        command_print(&c, "  ... and %u more\n", now.reported - shown);
    if (now.changed == 0 && now.unlisted == 0)
        command_print(&c, "Now: %u boot file(s) hashed again: all match the list.\n",
                      now.checked);
    else
        command_print(&c, "Now: %u boot file(s) hashed again: %u CHANGED in memory, %u not "
                      "listed.\n", now.checked, now.changed, now.unlisted);
    if (now.not_loaded > 0)
        command_print(&c, "     %u listed file(s) not loaded (%u critical): left out at boot, "
                      "or not on this stick.\n", now.not_loaded, now.critical_not_loaded);
    command_print(&c, "(The stick itself is not read again: a file changed now means memory "
                  "that was overwritten.)\n");
    return command_end(&c);
}
