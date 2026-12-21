/*
 * account_sys.c - SYS_ACCOUNT (abi/syscall.h; G8d stage 4).
 *
 * What the kernel shell's `users create/delete` and root's `passwd NAME`
 * did, as one narrow call: so a shell outside the kernel (kosh) and
 * Settings make and change accounts without a hidden kernel shell. The
 * rules are the shell's:
 *
 *   - root only; an agent never (an agent is never root, and is also
 *     refused by name here: its own words in its record);
 *   - root can't be deleted, nor the account logged in now;
 *   - a new account gets its home, /home/NAME; a deleted one's home is
 *     deleted or kept for root as NAME.old (session/homes.h);
 *   - accountk checks names and passwords and writes every change to the
 *     security log (proc/accounts.h).
 *
 * The request is copied once, and its password wiped in the kernel's copy
 * right after use. Nothing here keeps a lock across accountk's answer.
 */
#include "session/account_sys.h"
#include "session/homes.h"
#include "session/session.h"
#include "proc/accounts.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "abi/syscall.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/sha256.h"                 /* secure_zero */

_Static_assert(ACCOUNT_REQUEST_PASSWORD_MAX == ACCOUNT_PASSWORD_MAX + 1,
               "abi/syscall.h: a password's size");

static int64_t status_op(const struct cred *caller, uint64_t out_user, uint64_t out_size)
{
    if (out_size < sizeof(struct account_status))
        return -EINVAL;
    struct account_status st;
    memset(&st, 0, sizeof st);
    if (accounts_persistent())
        st.flags |= ACCOUNT_STATUS_PERSISTENT;
    char where[FILE_PATH_MAX];
    if (homes_where(where, sizeof where)) {
        st.flags |= ACCOUNT_STATUS_HOMES_KEPT;
        strlcpy(st.homes, where, sizeof st.homes);
    }
    /* Whether root still opens with "toor" is root's own business. */
    if (cred_is_root(caller) && account_root_password_is_default())
        st.flags |= ACCOUNT_STATUS_ROOT_DEFAULT;
    return copy_to_user((void *)out_user, &st, sizeof st) < 0 ? -EFAULT : 0;
}

static bool request_valid(const struct account_request *r)
{
    for (size_t i = 0; i < sizeof r->reserved; i++)
        if (r->reserved[i] != 0)
            return false;
    return memchr(r->name, '\0', sizeof r->name) != NULL && r->name[0] != '\0' &&
           memchr(r->password, '\0', sizeof r->password) != NULL;
}

static int64_t create_op(struct account_request *r, uint64_t out_user, uint64_t out_size)
{
    if (r->flags != 0)
        return -EINVAL;
    /* The out word is written first: once the account exists, the caller
     * must be able to learn about its home. */
    uint32_t extra = 0;
    if (out_size >= sizeof extra && copy_to_user((void *)out_user, &extra, sizeof extra) < 0)
        return -EFAULT;
    if (!account_name_valid(r->name))
        return -EINVAL;
    struct account_entry existing;
    if (account_by_name(r->name, &existing))
        return -EEXIST;
    uint32_t uid = 0;
    int err = account_create(r->name, r->password, &uid);
    secure_zero(r->password, sizeof r->password);
    if (err < 0)
        return err;
    if (homes_create(r->name, uid) < 0) {
        /* The account stands; homes_session_begin makes it at login. */
        extra = ACCOUNT_STATUS_HOME_LATER;
        if (out_size >= sizeof extra)
            copy_to_user((void *)out_user, &extra, sizeof extra);
    }
    return uid;
}

static int64_t delete_op(const struct account_request *r, uint64_t out_user, uint64_t out_size)
{
    if ((r->flags & ~ACCOUNT_DELETE_HOME) != 0 || r->password[0] != '\0')
        return -EINVAL;
    struct account_deleted done;
    memset(&done, 0, sizeof done);
    /* The answer's place is written now, while a bad one can still be
     * refused with nothing deleted. */
    if (out_user != 0) {
        if (out_size < sizeof done)
            return -EINVAL;
        if (copy_to_user((void *)out_user, &done, sizeof done) < 0)
            return -EFAULT;
    }
    if (strcmp(r->name, "root") == 0)
        return -EPERM;
    struct account_entry a;
    if (!account_by_name(r->name, &a) || a.uid == UID_NOBODY)
        return -ENOENT;
    char current[ACCOUNT_NAME_MAX];
    if (session_user(current, sizeof current, NULL) && strcmp(current, r->name) == 0)
        return -EBUSY;
    int err = account_delete(r->name);
    if (err < 0)
        return err;
    char kept[FILE_PATH_MAX];
    kept[0] = '\0';
    done.home_error = homes_retire(r->name, (r->flags & ACCOUNT_DELETE_HOME) != 0, kept,
                                   sizeof kept);
    if (done.home_error > 0)
        done.home_error = 0;
    if (done.home_error == 0 && strlen(kept) < sizeof done.kept)
        strlcpy(done.kept, kept, sizeof done.kept);
    if (out_user != 0)
        copy_to_user((void *)out_user, &done, sizeof done);    /* written once above */
    return 0;
}

static int64_t set_password_op(struct account_request *r)
{
    if (r->flags != 0)
        return -EINVAL;
    struct account_entry a;
    if (!account_by_name(r->name, &a) || a.uid == UID_NOBODY)
        return -ENOENT;
    int err = account_set_password(r->name, r->password);
    secure_zero(r->password, sizeof r->password);
    return err;
}

int64_t account_sys(struct process *me, uint32_t op, uint64_t request_user, uint64_t out_user,
                    uint64_t out_size)
{
    if (me == NULL)
        return -EPERM;
    struct cred caller = process_cred(me);
    if (caller.agent != 0)
        return -EACCES;
    if (op == ACCOUNT_STATUS)
        return request_user != 0 ? -EINVAL : status_op(&caller, out_user, out_size);
    if (op != ACCOUNT_CREATE && op != ACCOUNT_DELETE && op != ACCOUNT_SET_PASSWORD)
        return -EINVAL;
    if (!cred_is_root(&caller))
        return -EPERM;

    struct account_request r;
    int64_t result;
    if (copy_from_user(&r, (const void *)request_user, sizeof r) < 0)
        result = -EFAULT;
    else if (!request_valid(&r))
        result = -EINVAL;
    else if (op == ACCOUNT_CREATE)
        result = create_op(&r, out_user, out_size);
    else if (op == ACCOUNT_DELETE)
        result = delete_op(&r, out_user, out_size);
    else
        result = set_password_op(&r);
    secure_zero(&r, sizeof r);
    return result;
}
