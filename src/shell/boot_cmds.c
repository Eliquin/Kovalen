/*
 * boot_cmds.c - see boot_cmds.h.
 */
#include "shell/boot_cmds.h"
#include "shell/common.h"
#include "boot/verified_boot.h"
#include "boot/boot_policy.h"
#include "lib/kprintf.h"
#include "lib/string.h"

static const char *verdict_words(enum boot_verdict v)
{
    switch (v) {
    case BOOT_VERDICT_MET:       return "met: every boot file matched its hash";
    case BOOT_VERDICT_DEGRADED:  return "met without some optional files (left out)";
    case BOOT_VERDICT_UNCHECKED: return "not checked: no usable list of hashes";
    case BOOT_VERDICT_RESCUE:    return "NOT met: the services were not started";
    }
    return "not known";
}

#define SHOWN_MAX 12            /* files listed by name; the rest counted */

struct shown {
    unsigned count;
};

static void report(const char *path, enum boot_file_outcome outcome, bool critical,
                   void *context)
{
    struct shown *s = context;
    /* An optional file that isn't here is normal (the development list
     * names the test programs too): only counted. */
    if (outcome == BOOT_FILE_UNCHECKED && !critical)
        return;
    if (s->count++ >= SHOWN_MAX)
        return;
    const char *what = outcome == BOOT_FILE_CHANGED  ? "does NOT match its hash"
                     : outcome == BOOT_FILE_UNLISTED ? "is not in the list"
                                                     : "is listed, but not loaded";
    kprintf("  %s %s%s\n", path, what, critical ? " (a critical file)" : "");
}

void cmd_bootcheck(const char *args)
{
    if (args != NULL && args[0] != '\0') {
        kprintf("Usage: bootcheck   (the boot files' hashes: at boot, and again now)\n");
        return;
    }
    const struct verified_boot_status *st = verified_boot_status();
    const struct boot_policy_result *p = &st->policy;

    /* 1. What the boot found (its log has every line: 'log problems'). */
    kprintf("At boot (%s build, policy %s): %s\n",
            boot_policy_name(boot_policy_built()), boot_policy_name(p->policy),
            verdict_words(p->verdict));
    kprintf("  %u file(s) checked, %u changed, %u not listed, %u critical missing\n",
            p->checked, p->changed, p->unlisted, p->missing);
    if (p->fails_closed && p->reason[0] != '\0')
        kprintf("  %s: %s\n", p->policy == BOOT_POLICY_RELEASE ? "Why" :
                "A release build would have stopped", p->reason);
    if (st->first_problem[0] != '\0')
        kprintf("  First file left out: %s\n", st->first_problem);

    /* 2. The files the kernel kept, hashed again. */
    kprintf("Now: hashing the boot files in memory again...\n");
    kprintf("  (Only the copies the kernel kept: the stick is not read again, and the "
            "kernel's own image is not hashed again - the firmware and Limine checked it.)\n");
    struct shown shown = { 0 };
    struct verified_boot_recheck r;
    verified_boot_recheck(&r, report, &shown);
    switch (r.list) {
    case BOOT_LIST_ABSENT:
        kprintf("Now: no list of hashes was loaded - nothing to check against.\n");
        return;
    case BOOT_LIST_EMPTY:
        kprintf("Now: the list of hashes is empty - nothing to check against.\n");
        return;
    case BOOT_LIST_DAMAGED:
        kprintf("Now: the list of hashes is damaged - nothing to check against.\n");
        return;
    case BOOT_LIST_FOREIGN:
        kprintf("Now: the list of hashes is not the one this kernel was built with.\n");
        return;
    case BOOT_LIST_VALID:
        break;
    }
    if (shown.count > SHOWN_MAX)
        kprintf("  ... and %u more\n", shown.count - SHOWN_MAX);
    if (r.changed == 0 && r.unlisted == 0)
        kprintf("Now: %u boot file(s) hashed again: all match the list.\n", r.checked);
    else
        kprintf("Now: %u boot file(s) hashed again: %u CHANGED in memory, %u not listed.\n",
                r.checked, r.changed, r.unlisted);
    if (r.not_loaded > 0)
        kprintf("     %u listed file(s) not loaded (%u critical): left out at boot, or not on "
                "this stick.\n", r.not_loaded, r.critical_not_loaded);
    kprintf("(The stick itself is not read again: a file changed now means memory that was "
            "overwritten.)\n");
}
