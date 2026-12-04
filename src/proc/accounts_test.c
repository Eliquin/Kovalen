/*
 * accounts_test.c - tests for the accounts and passwords (proc/accounts.h).
 *
 * They make accounts named "kt..." and delete them again. The tests run
 * in "test mode": new passwords get 2 PBKDF2 rounds instead of 30000, and
 * wrong passwords cost no delay - the code paths are the same.
 */
#include "test/ktest.h"
#include "proc/accounts.h"
#include "session/session.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"

static void remove_test_accounts(void)
{
    static const char *const names[] = { "ktalice", "ktbob", "ktcarol", "ktalexandra" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        account_delete(names[i]);
}

KTEST(accounts_names_are_checked)
{
    KCHECK(account_name_valid("alice"));
    KCHECK(account_name_valid("_svc"));
    KCHECK(account_name_valid("bob-2"));
    KCHECK(account_name_valid("a234567890123456789012345678901"));      /* 31 */
    KCHECK(!account_name_valid("a2345678901234567890123456789012"));    /* 32 */
    KCHECK(!account_name_valid(""));
    KCHECK(!account_name_valid("Alice"));           /* lower case only        */
    KCHECK(!account_name_valid("1alice"));          /* not starting with a digit */
    KCHECK(!account_name_valid("al ice"));
    KCHECK(!account_name_valid("al/ice"));
    KCHECK(!account_name_valid("alice.old"));       /* how retired homes are named */
    KCHECK(!account_name_valid(".."));
    KCHECK(!account_name_valid("root"));
    KCHECK(!account_name_valid("nobody"));
    KCHECK(!account_name_valid("login"));
}

KTEST(accounts_root_has_the_built_in_password)
{
    accounts_test_mode(true);
    struct cred c = { 99, 99 };
    KCHECK_EQ(account_check_password("root", "toor", &c), 0);
    KCHECK_EQ(c.uid, UID_ROOT);
    KCHECK_EQ(account_check_password("root", "toorx", NULL), -EACCES);
    KCHECK_EQ(account_check_password("root", "too", NULL), -EACCES);
    KCHECK_EQ(account_check_password("root", "", NULL), -EACCES);
    KCHECK_EQ(account_check_password("root", "TOOR", NULL), -EACCES);
    accounts_test_mode(true);      /* (the tests run in test mode) */
}

KTEST(accounts_create_check_change_delete)
{
    accounts_test_mode(true);
    remove_test_accounts();
    size_t before = account_count();
    uint32_t alice, bob;
    KCHECK_EQ(account_create("ktalice", "wonder land", &alice), 0);
    KCHECK_EQ(account_create("ktbob", "builder", &bob), 0);
    KCHECK(alice >= ACCOUNT_FIRST_UID);
    KCHECK(bob != alice);
    KCHECK_EQ(account_count(), before + 2);
    KCHECK_EQ(account_create("ktalice", "again", NULL), -EEXIST);
    KCHECK_EQ(account_create("Bad Name", "x", NULL), -EINVAL);
    KCHECK_EQ(account_create("ktcarol", "", NULL), -EINVAL);           /* no password */
    KCHECK_EQ(account_create("ktcarol", "tab\there", NULL), -EINVAL);  /* control char */

    /* Each its own group, of the same number. */
    struct account_entry e;
    KCHECK(account_by_name("ktalice", &e));
    KCHECK_EQ(e.uid, alice);
    KCHECK_EQ(e.gid, alice);
    KCHECK_STR_EQ(e.group, "ktalice");
    KCHECK(account_group_exists(alice));

    /* Passwords: right, wrong, someone else's, an unknown name. */
    struct cred c;
    KCHECK_EQ(account_check_password("ktalice", "wonder land", &c), 0);
    KCHECK_EQ(c.uid, alice);
    KCHECK_EQ(c.gid, alice);
    KCHECK_EQ(account_check_password("ktalice", "wonder lane", NULL), -EACCES);
    KCHECK_EQ(account_check_password("ktalice", "builder", NULL), -EACCES);
    KCHECK_EQ(account_check_password("nosuchuser", "builder", NULL), -EACCES);
    KCHECK_EQ(account_check_password("nobody", "", NULL), -EACCES);    /* can't log in */

    /* A new password replaces the old one. */
    KCHECK_EQ(account_set_password("ktalice", "rabbit"), 0);
    KCHECK_EQ(account_check_password("ktalice", "wonder land", NULL), -EACCES);
    KCHECK_EQ(account_check_password("ktalice", "rabbit", NULL), 0);
    KCHECK_EQ(account_set_password("nosuchuser", "x"), -ENOENT);

    /* Homes on FAT are owned by name, in any case. */
    KCHECK_EQ(account_home_owner("ktalice", 7), alice);
    KCHECK_EQ(account_home_owner("KTALICE", 7), alice);
    KCHECK_EQ(account_home_owner("ktalice2", 8), UID_ROOT);
    KCHECK_EQ(account_home_owner("root", 4), UID_ROOT);

    KCHECK_EQ(account_delete("root"), -EPERM);
    KCHECK_EQ(account_delete("ktalice"), 0);
    KCHECK_EQ(account_delete("ktalice"), -ENOENT);
    KCHECK(!account_by_name("ktalice", &e));
    KCHECK_EQ(account_check_password("ktalice", "rabbit", NULL), -EACCES);
    KCHECK_EQ(account_home_owner("ktalice", 7), UID_ROOT);  /* its home: root's now */
    KCHECK_EQ(account_delete("ktbob"), 0);
    KCHECK_EQ(account_count(), before);
    accounts_test_mode(true);      /* (the tests run in test mode) */
}

KTEST(accounts_survive_a_reload_from_the_store)
{
    if (!accounts_persistent())
        return;                     /* no system disk on this machine */
    accounts_test_mode(true);
    remove_test_accounts();
    uint32_t uid;
    KCHECK_EQ(account_create("ktcarol", "persist me", &uid), 0);
    /* Read the file back: the account is in it, with its password. */
    KCHECK_EQ(accounts_reload(), 0);
    struct account_entry e;
    KCHECK(account_by_name("ktcarol", &e));
    KCHECK_EQ(e.uid, uid);
    KCHECK_EQ(account_check_password("ktcarol", "persist me", NULL), 0);
    /* The file holds no password, only its hash. */
    char where[FILE_PATH_MAX];
    void *data;
    size_t size;
    struct fs_info fs;
    KCHECK_EQ(vfs_statfs("/disk", &fs), 0);
    KCHECK_EQ(vfs_read_whole("/disk/LearnOS/System/accounts", 8192, &data, &size), 0);
    bool has_name = false, has_password = false;
    for (size_t i = 0; i + 10 <= size; i++) {
        has_name |= memcmp((char *)data + i, "ktcarol:", 8) == 0;
        has_password |= memcmp((char *)data + i, "persist me", 10) == 0;
    }
    kfree(data);
    (void)where;
    KCHECK(has_name);
    KCHECK(!has_password);
    KCHECK_EQ(account_delete("ktcarol"), 0);
    KCHECK_EQ(accounts_reload(), 0);
    KCHECK(!account_by_name("ktcarol", &e));
    accounts_test_mode(true);      /* (the tests run in test mode) */
}

KTEST(accounts_the_store_is_root_only)
{
    if (!accounts_persistent())
        return;
    struct cred old = cred_set_current(CRED_USER);
    struct vfs_file *f;
    int read = vfs_open("/disk/LearnOS/System/accounts", FILE_READ, &f);
    if (read == 0)
        vfs_close(f);
    struct file_info info;
    int listed = vfs_stat("/disk/LearnOS/System", &info);
    cred_set_current(old);
    KCHECK_EQ(read, -EACCES);
    KCHECK(listed == 0 || listed == -EACCES);
    if (listed == 0) {
        KCHECK_EQ(info.uid, UID_ROOT);
        KCHECK_EQ(info.mode & 077, 0);
    }
}

KTEST(login_is_refused_to_anyone_but_the_login_screen)
{
    /* A kernel thread is no login screen (programs are tested by
     * user/programs/permtest.c). */
    KCHECK_EQ(session_sys_login(LOGIN_TRY, "root", "toor", NULL), -EPERM);
    KCHECK_EQ(session_sys_login(99, NULL, NULL, NULL), -EINVAL);
    /* Nor the desktop: no unlocking (no password oracle for others). */
    KCHECK_EQ(session_sys_login(LOGIN_UNLOCK, NULL, "toor", NULL), -EPERM);
}
