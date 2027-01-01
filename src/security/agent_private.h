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
 * case): it is the person's alone. The record says so
 * (AGENT_RULE_FOLDER_OUTSIDE with its own words).
 *
 * A NAME IS NOT THE FOLDER (audit 17 review M-1): FAT gives ".search" the
 * 8.3 alias "SEARCH~1", NTFS keeps DOS names, and a lookup answers to
 * both. So the VFS also asks what a path's parts reach: a part that opens
 * the same entry as a private name beside it is refused like the name
 * itself (vfs_private_alias_locked, fs/vfs.c), on every file system.
 * Nor is a file in one that is handed to an agent: a handle received by
 * a port (PORT_RECEIVE), one left to an agent's program at its start, and
 * the revocation's closing are judged with both rules at the path the
 * file was opened at, which must still name that file (moved since:
 * refused; vfs_file_place_private; audit 17 reviews M1, r2 L1) - a
 * program of the person's that opened "SEARCH~1/index" can't hand it on.
 * (A mapping is judged at the path its cache was first opened at.) And
 * no file in one gets a second name elsewhere (vfs_link refuses it).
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

/* The private names, `*count` of them. */
static inline const char *const *agent_private_names(size_t *count)
{
    static const char *const names[] = { AGENT_PRIVATE_SEARCH };
    *count = sizeof names / sizeof names[0];
    return names;
}

/* Is `name` (one path component, `length` bytes, not '\0'-ended) one of
 * the private folders? */
static inline bool agent_private_name(const char *name, size_t length, bool ignore_case)
{
    size_t count;
    const char *const *names = agent_private_names(&count);
    for (size_t i = 0; i < count; i++) {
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
