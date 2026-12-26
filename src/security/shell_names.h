/*
 * shell_names.h - the command names kosh keeps for itself, which an
 * installed app may not take (K655).
 *
 * kosh (user/programs/kosh) runs a typed name in this order:
 *   1. its built-ins (KOSH_BUILTIN_NAMES: cd, exit, ...) - the shell itself;
 *   2. its words for other programs (KOSH_WORD_NAMES: `install X` runs
 *      `kondensar install X`, `hw` runs `sysmon --print board`, ...);
 *   3. a program in /bin;
 *   4. an installed app of that name (security/apps.h; the hash rule
 *      decides whether it runs).
 * The kernel already refuses to install an app under a /bin program's
 * name (apps_begin); it refuses these names too (apps.c), so a name always
 * means one thing. An app installed under such a name before this rule
 * existed is not hidden quietly: kosh refuses a word whose name is also
 * an installed app's and names both (kosh/run.c).
 *
 * One list for both: kosh's tables are checked against it (its
 * --selftest), and apps_begin reads it. No library calls, so the kernel
 * and a user program include it alike.
 */
#ifndef SECURITY_SHELL_NAMES_H
#define SECURITY_SHELL_NAMES_H

#include <stdbool.h>
#include <stddef.h>

#define KOSH_BUILTIN_NAMES "cd", "exit", "help", "jobs", "unset"
#define KOSH_WORD_NAMES    "install", "uninstall", "apps", "search", "hw", "boot"

/* Is `name` one of kosh's built-ins or words? */
static inline bool shell_name_reserved(const char *name)
{
    static const char *const reserved[] = { KOSH_BUILTIN_NAMES, KOSH_WORD_NAMES };
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++) {
        const char *a = reserved[i], *b = name;
        while (*a != '\0' && *a == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return true;
    }
    return false;
}

#endif
