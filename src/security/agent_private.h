/*
 * agent_private.h - the folders an agent's folder grant never covers,
 * wherever they are and whatever the grant says (audit 17 F5).
 *
 * A grant names a place, and everything under it is the agent's to read
 * (or write). But some folders the system keeps for the person hold a
 * summary of places far outside it: Search's index (~/.search, user/
 * programs/search/persist.c) lists the name and path of every file the
 * person can see, on every disk. A grant on the person's home would then
 * hand an agent the names in ~/Private, on a USB stick, in /vault - more
 * than any grant it was given. So no grant covers a folder of these names
 * (checked by path component, case folded where the file system ignores
 * case), and neither is a file in one handed to an agent: it is the
 * person's alone. The record says so (AGENT_RULE_FOLDER_OUTSIDE with its
 * own words).
 *
 * One list for both sides: the kernel's grant check (security/agents.c)
 * and the programs that keep such a folder (Search names its folder from
 * AGENT_PRIVATE_SEARCH). No library calls: the kernel and a user program
 * include it alike.
 */
#ifndef SECURITY_AGENT_PRIVATE_H
#define SECURITY_AGENT_PRIVATE_H

#include <stdbool.h>
#include <stddef.h>

#define AGENT_PRIVATE_SEARCH ".search"      /* Search's index: every name */

/* Is `name` (one path component, `length` bytes, not '\0'-ended) one of
 * the private folders? */
static inline bool agent_private_name(const char *name, size_t length, bool ignore_case)
{
    static const char *const names[] = { AGENT_PRIVATE_SEARCH };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        const char *p = names[i];
        size_t k = 0;
        for (; k < length && p[k] != '\0'; k++) {
            char a = name[k], b = p[k];
            if (ignore_case) {
                a = a >= 'A' && a <= 'Z' ? (char)(a - 'A' + 'a') : a;
                b = b >= 'A' && b <= 'Z' ? (char)(b - 'A' + 'a') : b;
            }
            if (a != b)
                break;
        }
        if (k == length && p[k] == '\0')
            return true;
    }
    return false;
}

/* Does `path` ('/'-separated; leading or doubled '/' allowed) pass
 * through one of them? */
static inline bool agent_private_path(const char *path, bool ignore_case)
{
    const char *p = path;
    while (*p != '\0') {
        while (*p == '/')
            p++;
        const char *start = p;
        while (*p != '\0' && *p != '/')
            p++;
        if (p > start && agent_private_name(start, (size_t)(p - start), ignore_case))
            return true;
    }
    return false;
}

#endif
