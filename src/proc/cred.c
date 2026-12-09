/*
 * cred.c - credentials, the accounts, and the permission check. See cred.h.
 */
#include "proc/cred.h"
#include "sched/thread.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/panic.h"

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

struct cred cred_begin_system_work(void)
{
    struct thread *t = thread_current();
    if (t == NULL)
        return CRED_ROOT;               /* before the scheduler: root anyway */
    struct cred saved = t->cred;
    t->cred = CRED_ROOT;
    return saved;
}

void cred_end_system_work(struct cred saved)
{
    struct thread *t = thread_current();
    if (t != NULL)
        t->cred = saved;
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
        /* A device (/dev/null) is never a program. */
        if ((want & ACCESS_EXEC) && info->type == FILE_TYPE_DEVICE)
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
    out[0] = type == FILE_TYPE_DIR ? 'd' : type == FILE_TYPE_LINK ? 'l' :
             type == FILE_TYPE_DEVICE ? 'c' : '-';
    for (int i = 0; i < 9; i++)
        out[1 + i] = (mode & (0400u >> i)) ? letters[i] : '-';
    if (mode & FILE_MODE_STICKY)
        out[9] = (mode & FILE_MODE_OTHER_X) ? 't' : 'T';
    out[10] = '\0';
}
