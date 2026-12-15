/*
 * cred.h - who a thread acts for (its CREDENTIALS), the user accounts, and
 * the permission check every file operation goes through.
 *
 * ACCOUNTS
 * root (uid 0, the administrator) and the people root creates (uid 1000
 * and up, each with a group of its own): proc/accounts.h. Someone logs
 * in (session/session.c) and from then on the desktop and every program
 * started from it run as them. The kernel's own threads (drivers, the
 * boot) act as root.
 *
 * WHERE CREDENTIALS LIVE
 * Every thread has its own (struct thread.cred): a kernel thread starts
 * with its creator's, a program's thread with its process's (which got
 * them from the program that started it). The file system asks
 * cred_current() - so a kernel thread that does work FOR a user (the
 * shell) is checked as that user, and the kernel's own work as root.
 */
#ifndef PROC_CRED_H
#define PROC_CRED_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/file.h"
#include "abi/syscall.h"

struct cred {
    uint32_t uid;
    uint32_t gid;
    /* The AGENT the thread acts for (security/agents.h, docs/AGENTS.md;
     * 0: none). Set only by the kernel when a program is started as an
     * agent, and inherited by everything it starts: no system call
     * changes it. Every permission check that sees it non-zero also asks
     * the agent's grants. An agent never has root's uid. The kernel's own
     * work (cred_begin_system_work: CRED_ROOT) runs without it. */
    uint32_t agent;
};

#define UID_ROOT    0u
#define GID_ROOT    0u
/* For tests: an ordinary account's numbers (no such account need
 * exist). */
#define UID_USER    1000u
#define GID_USERS   1000u

#define CRED_ROOT   ((struct cred){ UID_ROOT, GID_ROOT, 0 })
#define CRED_USER   ((struct cred){ UID_USER, GID_USERS, 0 })

static inline bool cred_is_root(const struct cred *c)
{
    return c->uid == UID_ROOT;
}

/* The calling thread's credentials (root before the scheduler runs). */
struct cred cred_current(void);
/* Change them (the shell's su/sudo, the session, tests). Returns the old
 * ones, to put back with another cred_set_current(). Only for KERNEL
 * threads: a program's credentials never change. */
struct cred cred_set_current(struct cred c);
/* May this thread use cred_set_current() - is it a kernel thread? */
bool        cred_can_switch(void);
/* For the kernel's OWN bookkeeping done inside a system call - making or
 * removing the folder a disk is mounted on - act as root, whatever thread
 * this is, and cred_end_system_work() puts the caller's back. Never
 * around anything a program chose (a path it named, its data): the
 * permission decision must already have been made. */
struct cred cred_begin_system_work(void);
void        cred_end_system_work(struct cred saved);

/* What may be done (combine with |). */
#define ACCESS_READ   4u
#define ACCESS_WRITE  2u
#define ACCESS_EXEC   1u

/*
 * May `c` do `want` to a file described by `info` (its mode, uid, gid)?
 * 0 or -EACCES. root may read and write anything, and run a file with any
 * x bit (directories: always).
 */
int cred_check(const struct cred *c, const struct file_info *info, unsigned want);

/*
 * May `c` delete or rename `entry`, which is in directory `dir`? The
 * caller has already checked w on dir; this adds the sticky rule: in a
 * sticky directory only the entry's owner, the directory's owner or root
 * may. 0 or -EACCES.
 */
int cred_check_sticky(const struct cred *c, const struct file_info *dir,
                      const struct file_info *entry);

/* Accounts. */
size_t      account_count(void);
/* The n-th account (0, 1, ...); false past the end. */
bool        account_at(size_t n, struct account_entry *out);
/* By name ("root"), by uid; false if there is none. */
bool        account_by_name(const char *name, struct account_entry *out);
bool        account_by_uid(uint32_t uid, struct account_entry *out);
/* The name of a user or group, or its number as text into `buffer`. */
const char *account_user_name(uint32_t uid, char *buffer, size_t size);
const char *account_group_name(uint32_t gid, char *buffer, size_t size);
/* Does group `gid` exist? */
bool        account_group_exists(uint32_t gid);

/* "rwxr-xr-x" (10 characters with the type: "drwxr-xr-x", "-rw-r--r--";
 * a sticky directory ends in 't'). `out` holds at least 11 bytes. */
void        mode_string(uint32_t type, uint32_t mode, char *out);

#endif
