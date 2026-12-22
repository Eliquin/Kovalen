/*
 * homes_sys.c - DISK_HOMES_STATUS, _RECOVERY, _RELEASE and _ATTACH
 * (abi/disk.h; G8d stage 4).
 *
 * What the kernel shell's `homes` did, as narrow calls, so the program
 * homes (user/commands/homes.c) runs outside the kernel. The rules are
 * the shell's: root only, never an agent (an agent is never root; it is
 * also refused by name, and the agent gate refuses SYS_DISK as a whole);
 * a new recovery key and opening locked homes need root's password,
 * checked as at the login screen (accountk's waits). proc/syscall_disk.c
 * copies each request in once and the answer out; the password in the
 * kernel's copy is wiped here right after use.
 * session/homes.c and session/vault.c do the work.
 */
#include "session/homes_sys.h"
#include "session/homes.h"
#include "session/vault.h"
#include "proc/accounts.h"
#include "block/crypt.h"
#include "abi/disk.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/sha256.h"                 /* secure_zero */

_Static_assert(sizeof(struct disk_homes_key) >= CRYPT_RECOVERY_TEXT,
               "abi/disk.h: a recovery key fits");
_Static_assert(sizeof(((struct disk_homes_request *)0)->password) > ACCOUNT_PASSWORD_MAX,
               "abi/disk.h: a password fits");

static int allowed(const struct cred *who)
{
    if (who->agent != 0)
        return -EACCES;
    return cred_is_root(who) ? 0 : -EPERM;
}

/* `name` onto the space-separated list `list` (size DISK_HOMES_NAMES);
 * false when it didn't fit (the list stays whole names only). */
static bool add_name(char *list, const char *name)
{
    size_t used = strlen(list);
    size_t need = strlen(name) + (used > 0 ? 1 : 0);
    if (used + need + 1 > DISK_HOMES_NAMES)
        return false;
    if (used > 0)
        list[used++] = ' ';
    strlcpy(list + used, name, DISK_HOMES_NAMES - used);
    return true;
}

int homes_sys_status(const struct cred *who, struct disk_homes_status *st)
{
    memset(st, 0, sizeof *st);
    int err = allowed(who);
    if (err < 0)
        return err;
    if (homes_released())
        st->flags |= DISK_HOMES_RELEASED;
    else if (homes_where(st->where, sizeof st->where))
        st->flags |= DISK_HOMES_ON_DISK;
    if (vault_root_password_is_recovery_key())
        st->flags |= DISK_HOMES_ROOT_IS_KEY;
    struct vault_status v;
    vault_get_status(&v);
    if (v.present) {
        st->flags |= DISK_HOMES_ENCRYPTED;
        strlcpy(st->device, v.device, sizeof st->device);
    }
    if (v.present && v.open) {
        st->flags |= DISK_HOMES_OPEN;
        if (v.hardware)
            st->flags |= DISK_HOMES_AES_NI;
        if (v.recovery)
            st->flags |= DISK_HOMES_RECOVERY_KEY;
        st->slots_used = v.slots_used;
        st->slots_max = CRYPT_SLOTS;
        st->iterations = v.iterations;
        st->data_bytes = v.data_bytes;
        struct account_entry a;
        for (size_t i = 0; account_at(i, &a); i++) {
            /* People and root; never service accounts or nobody. */
            if (a.uid != UID_ROOT && (a.uid < ACCOUNT_FIRST_UID || a.uid == UID_NOBODY))
                continue;
            bool has = vault_has_slot(a.name);
            if (!has && a.uid == UID_ROOT)
                continue;
            if (!add_name(has ? st->with_key : st->without_key, a.name))
                st->flags |= DISK_HOMES_NAMES_CUT;
        }
    }
    return 0;
}

/* A request's form: device "" (only SETUP names one), reserved 0, the
 * password NUL-terminated. */
static bool request_valid(const struct disk_homes_request *r)
{
    return r->reserved == 0 && r->device[0] == '\0' &&
           memchr(r->password, '\0', sizeof r->password) != NULL;
}

int homes_sys_recovery(const struct cred *who, struct disk_homes_request *r,
                       struct disk_homes_key *out)
{
    memset(out, 0, sizeof *out);
    int err = allowed(who);
    if (err == 0 && !request_valid(r))
        err = -EINVAL;
    if (err == 0 && !vault_is_open())
        err = -ENOENT;
    if (err == 0)
        err = r->password[0] == '\0' ? -EACCES
            : account_check_password("root", r->password, NULL) != 0 ? -EACCES : 0;
    secure_zero(r->password, sizeof r->password);
    if (err < 0)
        return err;
    char fresh[CRYPT_RECOVERY_TEXT];
    err = vault_new_recovery_key(fresh);
    if (err == 0)
        strlcpy(out->key, fresh, sizeof out->key);
    secure_zero(fresh, sizeof fresh);
    return err;
}

int homes_sys_release(const struct cred *who, struct disk_homes_busy *out)
{
    memset(out, 0, sizeof *out);
    int err = allowed(who);
    if (err < 0)
        return err;
    return homes_release(out->programs, sizeof out->programs);
}

int homes_sys_attach(const struct cred *who, struct disk_homes_request *r)
{
    int err = allowed(who);
    if (err == 0 && !request_valid(r))
        err = -EINVAL;
    if (err == 0)
        err = homes_reattach();
    if (err < 0 || !vault_present() || vault_is_open()) {
        secure_zero(r->password, sizeof r->password);
        return err;
    }
    /* Encrypted homes are findable again; root's password opens them
     * now, as at a login (vault.c hears every password check). */
    if (r->password[0] == '\0')
        return -ENOKEY;
    err = account_check_password("root", r->password, NULL);
    secure_zero(r->password, sizeof r->password);
    if (err != 0)
        return -EACCES;
    return vault_is_open() ? 0 : -ENOKEY;
}
