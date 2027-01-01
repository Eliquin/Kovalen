/*
 * accounts_test.c - tests for the accounts and passwords (proc/accounts.h).
 *
 * They make accounts named "kt..." and delete them again, through the
 * account service, accountk, which the kernel starts for the whole test
 * run (kernel.c) in "test mode": new passwords get 2 PBKDF2 rounds
 * instead of 30000, and wrong passwords cost no delay - the code paths
 * are the same. accountk's own tests: `accountk --selftest`.
 */
#include "test/ktest.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "session/session.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "security/security.h"

static void remove_test_accounts(void)
{
    static const char *const names[] = { "ktalice", "ktbob", "ktcarol", "ktalexandra" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        account_delete(names[i]);
}

KTEST(accounts_names_are_checked)
{
    /* The kernel's check: the form of a name (accountk has the full
     * rules, reserved names too: `accountk --selftest`). */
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
    /* ...and accountk refuses the reserved ones it keeps. */
    KCHECK_EQ(account_create("login", "valid password", NULL), -EINVAL);
    KCHECK_EQ(account_create("netk", "valid password", NULL), -EINVAL);
}

KTEST(accounts_root_has_the_built_in_password)
{
    accounts_test_mode(true);
    struct cred c = { 99, 99, 0 };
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
    KCHECK_EQ(account_create("ktbob", "builder bob", &bob), 0);
    KCHECK(alice >= ACCOUNT_FIRST_UID);
    KCHECK(bob != alice);
    KCHECK_EQ(account_count(), before + 2);
    KCHECK_EQ(account_create("ktalice", "again and again", NULL), -EEXIST);
    KCHECK_EQ(account_create("Bad Name", "valid password", NULL), -EINVAL);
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
    KCHECK_EQ(account_check_password("ktalice", "builder bob", NULL), -EACCES);
    KCHECK_EQ(account_check_password("nosuchuser", "builder bob", NULL), -EACCES);
    KCHECK_EQ(account_check_password("nobody", "", NULL), -EACCES);    /* can't log in */

    /* A new password replaces the old one. */
    KCHECK_EQ(account_set_password("ktalice", "white rabbit"), 0);
    KCHECK_EQ(account_check_password("ktalice", "wonder land", NULL), -EACCES);
    KCHECK_EQ(account_check_password("ktalice", "white rabbit", NULL), 0);
    KCHECK_EQ(account_set_password("nosuchuser", "valid password"), -ENOENT);

    /* The calls check who asks, not only the shell: another account
     * makes and deletes nothing, and sets only its own password. */
    struct cred before_cred = cred_set_current((struct cred){ alice, alice, 0 });
    KCHECK_EQ(account_create("ktmallory", "x", NULL), -EPERM);
    KCHECK_EQ(account_delete("ktbob"), -EPERM);
    KCHECK_EQ(account_set_password("ktbob", "stolen password"), -EPERM);
    KCHECK_EQ(account_set_password("root", "stolen password"), -EPERM);
    KCHECK_EQ(account_set_password("ktalice", "white rabbit"), 0);         /* her own */
    cred_set_current(before_cred);
    KCHECK_EQ(account_check_password("ktbob", "builder bob", NULL), 0);
    KCHECK(!account_by_name("ktmallory", &e));

    /* Homes on FAT are owned by name, in any case. */
    KCHECK_EQ(account_home_owner("ktalice", 7), alice);
    KCHECK_EQ(account_home_owner("KTALICE", 7), alice);
    KCHECK_EQ(account_home_owner("ktalice2", 8), UID_ROOT);
    KCHECK_EQ(account_home_owner("root", 4), UID_ROOT);

    KCHECK_EQ(account_delete("root"), -EPERM);
    KCHECK_EQ(account_delete("ktalice"), 0);
    KCHECK_EQ(account_delete("ktalice"), -ENOENT);
    KCHECK(!account_by_name("ktalice", &e));
    KCHECK_EQ(account_check_password("ktalice", "white rabbit", NULL), -EACCES);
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
    KCHECK_EQ(vfs_read_whole("/disk/Kovalen/System/accounts", 8192, &data, &size), 0);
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

/* The store belongs to the security service's account (K142), mode 0700:
 * an ordinary account can't read it, and root reads it as root. */
KTEST(accounts_the_store_is_root_only)
{
    if (!accounts_persistent())
        return;
    struct cred old = cred_set_current(CRED_USER);
    struct vfs_file *f;
    int read = vfs_open("/disk/Kovalen/System/accounts", FILE_READ, &f);
    if (read == 0)
        vfs_close(f);
    struct file_info info;
    int listed = vfs_stat("/disk/Kovalen/System", &info);
    cred_set_current(old);
    KCHECK_EQ(read, -EACCES);
    KCHECK(listed == 0 || listed == -EACCES);
    if (listed == 0) {
        KCHECK_EQ(info.uid, ACCOUNT_SVC_UID_SECURITYK);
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

/* ------------------------------------------------ the account service -- */

static int run(const char *const *argv, size_t argc, unsigned flags)
{
    struct process *p;
    int err = process_spawn_flags(argv[0], argv, argc, NULL, "/", flags, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

KTEST(accountk_passes_its_selftest)
{
    const char *selftest[] = { "accountk", "--selftest" };
    KCHECK_EQ(run(selftest, 2, 0), 0);
    const char *bad[] = { "accountk", "--no-such-option" };
    KCHECK_EQ(run(bad, 2, 0), 2);
}

KTEST(accounts_only_the_account_service_may_attach)
{
    KCHECK(accounts_service_attached());
    /* Started by hand: refused, exit 2. */
    const char *plain[] = { "accountk" };
    KCHECK_EQ(run(plain, 1, 0), 2);
    /* Another program can't be started as the service at all. */
    struct process *p;
    const char *spin[] = { "spin" };
    KCHECK_EQ(process_spawn_flags("spin", spin, 1, NULL, "/", SPAWN_ACCOUNT_SERVICE, &p),
              -EPERM);
    /* As the service while one is attached: refused, exit 3. */
    KCHECK_EQ(run(plain, 1, SPAWN_ACCOUNT_SERVICE), 3);
    KCHECK(accounts_service_attached());
    /* The kernel's own threads aren't the service either. */
    KCHECK_EQ(accounts_service_syscall(ACCOUNT_SVC_WAIT, 0, 0, 0), -EPERM);
    struct account_svc_answer a = { .id = 1 };
    KCHECK_EQ(accounts_service_syscall(ACCOUNT_SVC_ANSWER, (uint64_t)&a, 0, 0), -EPERM);
}

KTEST(accounts_the_service_is_protected)
{
    struct process *svc = accounts_service_process();
    KCHECK(svc != NULL);
    if (svc == NULL)
        return;
    KCHECK(security_process_protected(svc));
    KCHECK(process_unstoppable(svc));
    /* It runs as its own service account, not as root (K142). */
    struct cred c = process_cred(svc);
    KCHECK_EQ(c.uid, ACCOUNT_SVC_UID_ACCOUNTK);
    KCHECK_EQ(c.gid, ACCOUNT_SVC_UID_ACCOUNTK);
    process_put(svc);
}

KTEST(accounts_the_directory_has_root_and_the_service_accounts)
{
    struct account_entry e;
    KCHECK(account_by_name("root", &e));
    KCHECK_EQ(e.uid, UID_ROOT);
    KCHECK(account_by_name("netk", &e));
    KCHECK_EQ(e.uid, 100u);
    KCHECK_EQ(e.gid, 100u);
    KCHECK(account_by_name("accountk", &e));
    KCHECK_EQ(e.uid, 101u);
    KCHECK(account_by_name("securityk", &e));
    KCHECK_EQ(e.uid, 102u);
    KCHECK(account_by_name("diskk", &e));
    KCHECK_EQ(e.uid, 103u);
    KCHECK_EQ(account_check_password("securityk", "", NULL), -EACCES);
    /* A service account: no password to check, no home of its own. */
    KCHECK_EQ(account_check_password("netk", "", NULL), -EACCES);
    KCHECK_EQ(account_check_password("netk", "netk", NULL), -EACCES);
    KCHECK_EQ(account_home_owner("netk", 4), UID_ROOT);
    KCHECK(account_people_count() < account_count());
    /* The people come first (a list cut at ACCOUNT_LIST_MAX keeps them). */
    bool service_seen = false, person_after = false;
    for (size_t i = 0; account_at(i, &e); i++) {
        bool service = e.uid >= 100 && e.uid <= 999;
        person_after |= service_seen && !service;
        service_seen |= service;
    }
    KCHECK(service_seen);
    KCHECK(!person_after);
}

static void entry(struct account_svc_entry *e, const char *name, uint32_t uid, uint32_t flags)
{
    memset(e, 0, sizeof *e);
    strlcpy(e->name, name, sizeof e->name);
    e->uid = e->gid = uid;
    e->flags = flags;
}

/* The service accounts are the kernel's: accountk can't add one, drop
 * one or give one another number (K142) - a service account is who
 * securityk and accountk run as. */
KTEST(accounts_the_service_accounts_are_fixed)
{
    struct account_svc_entry list[8];
    entry(&list[0], "root", 0, 0);
    entry(&list[1], "alice", 1000, 0);
    entry(&list[2], "netk", 100, ACCOUNT_ENTRY_SERVICE);
    entry(&list[3], "accountk", 101, ACCOUNT_ENTRY_SERVICE);
    entry(&list[4], "securityk", 102, ACCOUNT_ENTRY_SERVICE);
    entry(&list[5], "diskk", 103, ACCOUNT_ENTRY_SERVICE);
    KCHECK(accounts_directory_acceptable(list, 6));
    KCHECK(!accounts_directory_acceptable(list, 5));            /* diskk dropped */
    entry(&list[6], "extra", 104, ACCOUNT_ENTRY_SERVICE);
    KCHECK(!accounts_directory_acceptable(list, 7));            /* one added */
    entry(&list[6], "bob", 1001, 0);
    KCHECK(accounts_directory_acceptable(list, 7));
    entry(&list[4], "securityk", 1002, 0);                      /* made a person */
    KCHECK(!accounts_directory_acceptable(list, 7));
    entry(&list[4], "securityk", 200, ACCOUNT_ENTRY_SERVICE);   /* another number */
    KCHECK(!accounts_directory_acceptable(list, 7));
    entry(&list[4], "securityk", 102, ACCOUNT_ENTRY_SERVICE);
    entry(&list[1], "alice", 101, 0);                           /* a person as 101 */
    KCHECK(!accounts_directory_acceptable(list, 7));
}

static bool wait_attached(bool want, uint64_t ms)
{
    uint64_t end = timer_uptime_ms() + ms;
    while (accounts_service_attached() != want && timer_uptime_ms() < end)
        thread_sleep_ms(10);
    return accounts_service_attached() == want;
}

KTEST(accounts_without_the_service_nothing_is_checked_and_a_new_one_takes_over)
{
    account_delete("ktkill");
    KCHECK_EQ(account_create("ktkill", "before the kill", NULL), 0);
    struct process *svc = accounts_service_process();
    KCHECK(svc != NULL);
    if (svc == NULL)
        return;
    KCHECK_EQ(process_kill(svc), 0);    /* the kernel may; no program can */
    process_put(svc);
    KCHECK(wait_attached(false, 3000));

    /* No service: every check and change fails, and says why; the
     * directory stays as it was. */
    struct cred c;
    KCHECK_EQ(account_check_password("ktkill", "before the kill", &c), -EHOSTDOWN);
    KCHECK_EQ(account_check_password("root", "toor", &c), -EHOSTDOWN);
    KCHECK_EQ(account_create("ktother", "other password", NULL), -EHOSTDOWN);
    KCHECK_EQ(account_set_password("ktkill", "other password"), -EHOSTDOWN);
    /* K1435: the kernel judges a new password itself, before accountk is
     * asked (accountk judges it again): refused here without a service. */
    KCHECK_EQ(account_create("ktother", "short", NULL), -EINVAL);
    KCHECK_EQ(account_create("ktother", "Password", NULL), -EINVAL);
    KCHECK_EQ(account_set_password("ktkill", "1234567"), -EINVAL);
    KCHECK_EQ(account_set_password("ktkill", "iloveyou"), -EINVAL);
    KCHECK_EQ(account_set_password("root", "toor"), -EHOSTDOWN);   /* the one exception */
    KCHECK_EQ(account_wait_ms("ktkill"), 0);
    struct account_entry e;
    KCHECK(account_by_name("ktkill", &e));

    /* A new one reads the accounts again (from the disk, or - on a
     * machine without one - starts from root alone). */
    KCHECK_EQ(accounts_service_start(false, 5000), 0);
    KCHECK(accounts_service_attached());
    KCHECK_EQ(account_check_password("root", "toor", &c), 0);
    if (accounts_persistent()) {
        KCHECK_EQ(account_check_password("ktkill", "before the kill", &c), 0);
        KCHECK_EQ(account_delete("ktkill"), 0);
    } else {
        /* Memory only: gone with the old accountk. ktuser too: make it
         * again, the other tests need it. */
        KCHECK(!account_by_name("ktkill", &e));
        uint32_t uid;
        if (!account_by_name("ktuser", &e))
            KCHECK_EQ(account_create("ktuser", KTUSER_PASSWORD, &uid), 0);
    }
}
