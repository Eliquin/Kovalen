/*
 * cred.c - credentials, the accounts, and the permission check. See cred.h.
 */
#include "proc/cred.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/panic.h"

/* ----------------------------------------------------------- accounts -- */

static const struct account_entry accounts[] = {
    { UID_ROOT, GID_ROOT,  "root", "root",  "The administrator: may change anything" },
    { UID_USER, GID_USERS, "user", "users", "The person at the computer" },
};
#define ACCOUNT_COUNT (sizeof accounts / sizeof accounts[0])
_Static_assert(ACCOUNT_COUNT <= ACCOUNT_LIST_MAX, "SYS_ACCOUNT_LIST must fit them all");

size_t account_count(void)
{
    return ACCOUNT_COUNT;
}

bool account_at(size_t n, struct account_entry *out)
{
    if (n >= ACCOUNT_COUNT)
        return false;
    *out = accounts[n];
    return true;
}

bool account_by_name(const char *name, struct account_entry *out)
{
    for (size_t i = 0; i < ACCOUNT_COUNT; i++)
        if (strcmp(accounts[i].name, name) == 0) {
            *out = accounts[i];
            return true;
        }
    return false;
}

bool account_by_uid(uint32_t uid, struct account_entry *out)
{
    for (size_t i = 0; i < ACCOUNT_COUNT; i++)
        if (accounts[i].uid == uid) {
            *out = accounts[i];
            return true;
        }
    return false;
}

const char *account_user_name(uint32_t uid, char *buffer, size_t size)
{
    for (size_t i = 0; i < ACCOUNT_COUNT; i++)
        if (accounts[i].uid == uid)
            return accounts[i].name;
    ksnprintf(buffer, size, "%u", uid);
    return buffer;
}

const char *account_group_name(uint32_t gid, char *buffer, size_t size)
{
    for (size_t i = 0; i < ACCOUNT_COUNT; i++)
        if (accounts[i].gid == gid)
            return accounts[i].group;
    ksnprintf(buffer, size, "%u", gid);
    return buffer;
}

bool account_group_exists(uint32_t gid)
{
    for (size_t i = 0; i < ACCOUNT_COUNT; i++)
        if (accounts[i].gid == gid)
            return true;
    return false;
}

/* -------------------------------------------------------- credentials -- */

struct cred cred_current(void)
{
    struct thread *t = thread_current();
    return t != NULL ? t->cred : CRED_ROOT;
}

struct cred cred_set_current(struct cred c)
{
    struct thread *t = thread_current();
    KASSERT(t != NULL && t->process == NULL);       /* kernel threads only */
    struct cred old = t->cred;
    t->cred = c;
    return old;
}

bool cred_can_switch(void)
{
    struct thread *t = thread_current();
    return t != NULL && t->process == NULL;
}

/* ------------------------------------------------------------- checks -- */

int cred_check(const struct cred *c, const struct file_info *info, unsigned want)
{
    if (cred_is_root(c)) {
        /* root: everything, but running needs SOME x bit - a data file
         * is no program even for the administrator. */
        if ((want & ACCESS_EXEC) && info->type == FILE_TYPE_FILE &&
            (info->mode & (FILE_MODE_OWNER_X | FILE_MODE_GROUP_X | FILE_MODE_OTHER_X)) == 0)
            return -EACCES;
        return 0;
    }
    /* The one set of bits that applies: owner, else group, else others. */
    unsigned shift = c->uid == info->uid ? 6 : c->gid == info->gid ? 3 : 0;
    unsigned have = (info->mode >> shift) & 7u;
    return (want & ~have) == 0 ? 0 : -EACCES;
}

int cred_check_sticky(const struct cred *c, const struct file_info *dir,
                      const struct file_info *entry)
{
    if (!(dir->mode & FILE_MODE_STICKY) || cred_is_root(c))
        return 0;
    return c->uid == entry->uid || c->uid == dir->uid ? 0 : -EACCES;
}

void mode_string(uint32_t type, uint32_t mode, char *out)
{
    static const char letters[] = "rwxrwxrwx";
    out[0] = type == FILE_TYPE_DIR ? 'd' : '-';
    for (int i = 0; i < 9; i++)
        out[1 + i] = (mode & (0400u >> i)) ? letters[i] : '-';
    if (mode & FILE_MODE_STICKY)
        out[9] = (mode & FILE_MODE_OTHER_X) ? 't' : 'T';
    out[10] = '\0';
}
