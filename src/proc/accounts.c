/*
 * accounts.c - the kernel's end of the accounts (accounts.h): the
 * directory accountk publishes, and the channel to accountk
 * (abi/accountservice.h, docs/SERVICES.md section 13).
 *
 * THE REQUESTS
 * A thread that needs accountk (a login, `su`, `users create`) fills one
 * of REQUEST_SLOTS slots and sleeps until the answer, accountk's end, or
 * ACCOUNTS_REQUEST_TIMEOUT_MS. accountk takes the oldest untaken slot
 * (ACCOUNT_SVC_WAIT): the passwords in it are wiped from the kernel as
 * soon as they are copied out. ACCOUNT_SVC_ANSWER completes the slot of
 * that number - only one that is taken and not yet answered; anything
 * else is -ENOENT and changes nothing.
 *
 * WHAT THE KERNEL DOESN'T TAKE ON TRUST
 *   - an identity: a yes to a CHECK gives only the uid and gid the
 *     directory has for that name (a person's or root's, never a service
 *     account's); an answer that says otherwise is refused and logged;
 *   - the directory: checked whole before it replaces the old one
 *     (publish_check);
 *   - security log lines: only the kinds about accounts, stamped with
 *     who asked the request they are about, not who accountk says.
 *
 * A REQUEST THAT TAKES TOO LONG fails with -ETIMEDOUT. If accountk had
 * taken it, accountk is stuck: it is stopped, and initk starts it again.
 * When accountk ends, every request in flight fails with -EHOSTDOWN.
 *
 * LOCKS
 *   directory_lock (spinlock)  the directory; held only to copy.
 *   service_lock (spinlock)    who the service is, the slots.
 *   store_lock (mutex)         the store folder.
 * Never one inside another (the FAT driver asks account_home_owner()
 * with its own lock held: the directory lock is the last of any).
 */
#include "proc/accounts.h"
#include "security/agents.h"
#include "session/vault.h"
#include "session/homes.h"
#include "proc/process.h"
#include "proc/uaccess.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/string.h"
#include "lib/password_rule.h"         /* K1435 */
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "security/security.h"
#include "boot/boot_info.h"
#include "boot/verified_boot.h"    /* boot_weakening_option */
#include "fs/vfs.h"

#define REQUEST_SLOTS   16
#define STOP_WAIT_MS    2000
/* Root's flags while the accounts file is damaged or can't be read. */
#define STORE_LOCKED    (ACCOUNT_ENTRY_STORE_DAMAGED | ACCOUNT_ENTRY_STORE_UNREADABLE)

/* ---------------------------------------------------------- directory -- */

static struct spinlock directory_lock = SPINLOCK_INIT("accounts directory");
static struct account_svc_entry directory[ACCOUNT_SVC_DIRECTORY_MAX];
static size_t   directory_count;
static uint32_t session_uid;            /* UID_ROOT: nobody in            */
static bool     test_mode;

static struct mutex store_lock = MUTEX_INIT(store_lock, "accounts store");
static char         store_folder[FILE_PATH_MAX];    /* "": memory only */
/* A system disk was found but takes no writes (accounts_store_refused,
 * K1022): no store folder, yet not "no disk" either - accountk keeps
 * the accounts in memory and every change is refused as unsaved. */
static bool         store_refused;

static const struct {
    const char *name;
    uint32_t    uid;
} builtin_services[ACCOUNT_SVC_SERVICE_COUNT] = ACCOUNT_SVC_SERVICE_ACCOUNTS;

/* Before any account service: root and the built-in service accounts, so
 * initk can start securityk and accountk as theirs. */
static void root_and_services(void)
{
    memset(directory, 0, sizeof directory);
    strlcpy(directory[0].name, "root", sizeof directory[0].name);
    for (size_t i = 0; i < ACCOUNT_SVC_SERVICE_COUNT; i++) {
        struct account_svc_entry *e = &directory[1 + i];
        strlcpy(e->name, builtin_services[i].name, sizeof e->name);
        e->uid = e->gid = builtin_services[i].uid;
        e->flags = ACCOUNT_ENTRY_SERVICE;
    }
    directory_count = 1 + ACCOUNT_SVC_SERVICE_COUNT;
}

/* Is it one of the built-in service accounts, with its own number? */
static bool builtin_service(const char *name, uint32_t uid)
{
    for (size_t i = 0; i < ACCOUNT_SVC_SERVICE_COUNT; i++)
        if (strcmp(name, builtin_services[i].name) == 0)
            return uid == builtin_services[i].uid;
    return false;
}

void accounts_init(void)
{
    uint64_t flags = spin_lock_irqsave(&directory_lock);
    root_and_services();
    session_uid = UID_ROOT;
    spin_unlock_irqrestore(&directory_lock, flags);
}

/* Lock held. */
static const struct account_svc_entry *find_locked(const char *name)
{
    for (size_t i = 0; i < directory_count; i++)
        if (strcmp(directory[i].name, name) == 0)
            return &directory[i];
    return NULL;
}

static const struct account_svc_entry *find_uid_locked(uint32_t uid)
{
    for (size_t i = 0; i < directory_count; i++)
        if (directory[i].uid == uid)
            return &directory[i];
    return NULL;
}

static void entry_of(const struct account_svc_entry *a, struct account_entry *out)
{
    memset(out, 0, sizeof *out);
    out->uid = a->uid;
    out->gid = a->gid;
    strlcpy(out->name, a->name, sizeof out->name);
    strlcpy(out->group, a->name, sizeof out->group);
    strlcpy(out->description,
            a->uid == UID_ROOT                    ? "The administrator: may change anything"
            : a->flags & ACCOUNT_ENTRY_SERVICE    ? "A system service: can't log in"
                                                  : "A person who uses this computer",
            sizeof out->description);
}

static void nobody_entry(struct account_entry *out)
{
    memset(out, 0, sizeof *out);
    out->uid = UID_NOBODY;
    out->gid = GID_NOBODY;
    strlcpy(out->name, "nobody", sizeof out->name);
    strlcpy(out->group, "nobody", sizeof out->group);
    strlcpy(out->description, "The login screen: may touch nothing", sizeof out->description);
}

/* The entry of `name` (a copy); false if there is none. */
static bool directory_get(const char *name, struct account_svc_entry *out)
{
    uint64_t flags = spin_lock_irqsave(&directory_lock);
    const struct account_svc_entry *a = find_locked(name);
    if (a != NULL)
        *out = *a;
    spin_unlock_irqrestore(&directory_lock, flags);
    return a != NULL;
}

bool account_name_valid(const char *name)
{
    size_t n = strnlen(name, ACCOUNT_NAME_MAX);
    if (n == 0 || n >= ACCOUNT_NAME_MAX)
        return false;
    if (!((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
        return false;
    for (size_t i = 1; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return strcmp(name, "root") != 0 && strcmp(name, "nobody") != 0;
}

static bool password_valid(const char *password)
{
    size_t n = strnlen(password, ACCOUNT_PASSWORD_MAX + 1);
    if (n == 0 || n > ACCOUNT_PASSWORD_MAX)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)password[i] < 0x20 || password[i] == 0x7f)
            return false;
    return true;
}

static bool is_built_in(const char *password)
{
    return strcmp(password, ACCOUNT_DEFAULT_ROOT_PASSWORD) == 0;
}

/* K1435: every new password meets the rule (lib/password_rule.h: at
 * least PASSWORD_MIN_CHARACTERS (8) characters - not bytes - and not one of
 * the most common), and is not root's built-in one. Checked here before
 * accountk is asked, and by accountk again. */
bool account_new_password_acceptable(const char *password)
{
    return password_valid(password) && password_rule_met(password) &&
           !is_built_in(password);
}

bool account_must_change_password(const char *name)
{
    struct account_svc_entry e;
    return directory_get(name, &e) && (e.flags & ACCOUNT_ENTRY_MUST_CHANGE);
}

bool account_root_password_is_default(void)
{
    struct account_svc_entry e;
    return directory_get("root", &e) && (e.flags & ACCOUNT_ENTRY_DEFAULT_PASSWORD);
}

static char lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

uint32_t account_home_owner(const char *name, size_t length)
{
    if (length == 0 || length >= ACCOUNT_NAME_MAX)
        return UID_ROOT;
    char wanted[ACCOUNT_NAME_MAX];
    for (size_t i = 0; i < length; i++)
        wanted[i] = lower(name[i]);
    wanted[length] = '\0';
    uint64_t flags = spin_lock_irqsave(&directory_lock);
    const struct account_svc_entry *a = find_locked(wanted);
    uint32_t uid = a != NULL && !(a->flags & ACCOUNT_ENTRY_SERVICE) ? a->uid : UID_ROOT;
    spin_unlock_irqrestore(&directory_lock, flags);
    return uid;
}

void account_session_set(uint32_t uid)
{
    __atomic_store_n(&session_uid, uid, __ATOMIC_RELEASE);
}

uint32_t account_session_uid(void)
{
    return __atomic_load_n(&session_uid, __ATOMIC_ACQUIRE);
}

size_t account_count(void)
{
    uint64_t flags = spin_lock_irqsave(&directory_lock);
    size_t n = directory_count;
    spin_unlock_irqrestore(&directory_lock, flags);
    return n;
}

size_t account_people_count(void)
{
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&directory_lock);
    for (size_t i = 0; i < directory_count; i++)
        n += !(directory[i].flags & ACCOUNT_ENTRY_SERVICE);
    spin_unlock_irqrestore(&directory_lock, flags);
    return n;
}

/* The people (and root) first, as accountk publishes them, then the
 * service accounts: a list cut short at ACCOUNT_LIST_MAX keeps people. */
bool account_at(size_t n, struct account_entry *out)
{
    bool found = false;
    uint64_t flags = spin_lock_irqsave(&directory_lock);
    if (n < directory_count) {
        entry_of(&directory[n], out);
        found = true;
    }
    spin_unlock_irqrestore(&directory_lock, flags);
    return found;
}

bool account_by_name(const char *name, struct account_entry *out)
{
    if (strcmp(name, "nobody") == 0) {
        nobody_entry(out);
        return true;
    }
    uint64_t flags = spin_lock_irqsave(&directory_lock);
    const struct account_svc_entry *a = find_locked(name);
    if (a != NULL)
        entry_of(a, out);
    spin_unlock_irqrestore(&directory_lock, flags);
    return a != NULL;
}

bool account_by_uid(uint32_t uid, struct account_entry *out)
{
    if (uid == UID_NOBODY) {
        nobody_entry(out);
        return true;
    }
    uint64_t flags = spin_lock_irqsave(&directory_lock);
    const struct account_svc_entry *a = find_uid_locked(uid);
    if (a != NULL)
        entry_of(a, out);
    spin_unlock_irqrestore(&directory_lock, flags);
    return a != NULL;
}

const char *account_user_name(uint32_t uid, char *buffer, size_t size)
{
    struct account_entry e;
    if (account_by_uid(uid, &e))
        strlcpy(buffer, e.name, size);
    else
        ksnprintf(buffer, size, "%u", uid);
    return buffer;
}

const char *account_group_name(uint32_t gid, char *buffer, size_t size)
{
    /* Every account's group is its own, of the same number. */
    struct account_entry e;
    if (account_by_uid(gid, &e) && e.gid == gid)
        strlcpy(buffer, e.group, size);
    else
        ksnprintf(buffer, size, "%u", gid);
    return buffer;
}

bool account_group_exists(uint32_t gid)
{
    struct account_entry e;
    return account_by_uid(gid, &e) && e.gid == gid;
}

/* -------------------------------------------------------- the service -- */

struct slot {
    bool     used, taken, done;
    uint64_t id;
    struct account_svc_request *request;    /* kmalloc'd, the asker's      */
    struct account_svc_answer answer;
};

static struct spinlock service_lock = SPINLOCK_INIT("account service");
static struct wait_queue work_queue = WAIT_QUEUE_INIT(work_queue, "account requests");
static struct wait_queue done_queue = WAIT_QUEUE_INIT(done_queue, "account answers");
/* --- under service_lock --- */
static struct process *service;
static bool rescue_pending;             /* the next to attach: the rescue's */
static struct slot slots[REQUEST_SLOTS];
static uint64_t next_id = 1;
static bool reset_handed_over;          /* reset-root-password: once a boot */

bool accounts_service_attached(void)
{
    return __atomic_load_n(&service, __ATOMIC_ACQUIRE) != NULL;
}

static bool is_service(const struct process *p)
{
    return p != NULL && __atomic_load_n(&service, __ATOMIC_ACQUIRE) == p;
}

struct process *accounts_service_process(void)
{
    uint64_t flags = spin_lock_irqsave(&service_lock);
    struct process *p = service;
    if (p != NULL)
        process_get(p);
    spin_unlock_irqrestore(&service_lock, flags);
    return p;
}

/* service_lock held: every request in flight fails with `result`. */
static void fail_all_locked(int64_t result)
{
    for (size_t i = 0; i < REQUEST_SLOTS; i++) {
        struct slot *s = &slots[i];
        if (s->used && !s->done) {
            memset(&s->answer, 0, sizeof s->answer);
            s->answer.id = s->id;
            s->answer.result = result;
            s->done = true;
        }
    }
    wait_queue_wake_all(&done_queue);
}

void accounts_service_ended(struct process *p)
{
    uint64_t flags = spin_lock_irqsave(&service_lock);
    bool was = service == p;
    if (was) {
        __atomic_store_n(&service, NULL, __ATOMIC_RELEASE);
        fail_all_locked(-EHOSTDOWN);
        wait_queue_wake_all(&work_queue);
    }
    spin_unlock_irqrestore(&service_lock, flags);
    if (was)
        klog_warn("Accounts: the account service (pid %ld) ended: no logins or account "
                  "changes until it is back", p->pid);
}

/* Who is asking, for the security log. */
static void caller(uint32_t *uid, int64_t *pid)
{
    struct process *me = process_current();
    struct cred c = me != NULL ? process_cred(me) : cred_current();
    *uid = c.uid;
    *pid = me != NULL ? process_pid(me) : 0;
}

/* The account service didn't answer a request it had taken: it is stuck.
 * Stop it (initk starts it again) and wait until it is gone. */
static void stop_stuck_service(int64_t pid)
{
    klog_fail("Accounts: the account service did not answer in %d s; stopping it",
              ACCOUNTS_REQUEST_TIMEOUT_MS / 1000);
    security_event(SECURITY_EVENT_SERVICE, UID_ROOT, 0, ACCOUNTS_SERVICE_PROGRAM,
                   "did not answer in %d s: stopped, to be started again",
                   ACCOUNTS_REQUEST_TIMEOUT_MS / 1000);
    struct process *p = process_find(pid);
    if (p == NULL)
        return;
    process_kill(p);
    process_put(p);
    uint64_t until = timer_deadline_ms(STOP_WAIT_MS);
    uint64_t flags = spin_lock_irqsave(&service_lock);
    while (service != NULL && service->pid == pid && timer_ticks() < until)
        wait_queue_wait(&done_queue, &service_lock, until);
    spin_unlock_irqrestore(&service_lock, flags);
}

/*
 * Ask accountk. `request` (kmalloc'd, filled but for id and asker) is
 * wiped and freed here. The answer in *out; its result is returned.
 */
static int64_t ask(struct account_svc_request *request, struct account_svc_answer *out)
{
    memset(out, 0, sizeof *out);
    caller(&request->asker_uid, &request->asker_pid);
    struct process *me = process_current();
    int64_t result;
    int64_t stuck_pid = 0;
    if (me != NULL && is_service(me)) {
        result = -EDEADLK;              /* accountk never waits for itself */
        goto out;
    }
    uint64_t deadline = timer_deadline_ms(ACCOUNTS_REQUEST_TIMEOUT_MS);
    uint64_t flags = spin_lock_irqsave(&service_lock);
    struct slot *s = NULL;
    for (;;) {
        if (service == NULL) {
            result = -EHOSTDOWN;
            break;
        }
        for (size_t i = 0; i < REQUEST_SLOTS && s == NULL; i++)
            if (!slots[i].used)
                s = &slots[i];
        if (s != NULL) {
            result = 0;
            break;
        }
        if (timer_ticks() >= deadline) {
            result = -ETIMEDOUT;
            break;
        }
        wait_queue_wait(&done_queue, &service_lock, deadline);  /* a slot frees */
    }
    if (s != NULL) {
        request->id = next_id++;
        s->used = true;
        s->taken = s->done = false;
        s->id = request->id;
        s->request = request;
        wait_queue_wake_all(&work_queue);
        while (!s->done && timer_ticks() < deadline)
            wait_queue_wait(&done_queue, &service_lock, deadline);
        if (s->done) {
            *out = s->answer;
            result = s->answer.result;
        } else {
            result = -ETIMEDOUT;
            if (s->taken && service != NULL)
                stuck_pid = service->pid;
        }
        memset(s, 0, sizeof *s);
        wait_queue_wake_all(&done_queue);       /* a slot is free */
    }
    spin_unlock_irqrestore(&service_lock, flags);
    if (stuck_pid != 0)
        stop_stuck_service(stuck_pid);
out:
    secure_zero(request, sizeof *request);
    kfree(request);
    return result;
}

/* A request of `kind` about `name`, with up to two passwords. NULL if
 * there is no memory; *err says why it can't be asked at all. */
static struct account_svc_request *new_request(uint32_t kind, const char *name,
                                               const char *secret, const char *secret2,
                                               int *err)
{
    *err = 0;
    if (name != NULL && strnlen(name, ACCOUNT_NAME_MAX) >= ACCOUNT_NAME_MAX)
        *err = -ENAMETOOLONG;
    if ((secret != NULL && strnlen(secret, ACCOUNT_SVC_SECRET_MAX) > ACCOUNT_PASSWORD_MAX) ||
        (secret2 != NULL && strnlen(secret2, ACCOUNT_SVC_SECRET_MAX) > ACCOUNT_PASSWORD_MAX))
        *err = -EINVAL;
    if (*err < 0)
        return NULL;
    struct account_svc_request *r = kzalloc(sizeof *r);
    if (r == NULL) {
        *err = -ENOMEM;
        return NULL;
    }
    r->kind = kind;
    if (name != NULL)
        strlcpy(r->name, name, sizeof r->name);
    if (secret != NULL)
        strlcpy(r->secret, secret, sizeof r->secret);
    if (secret2 != NULL)
        strlcpy(r->secret2, secret2, sizeof r->secret2);
    return r;
}

static int64_t ask_simple(uint32_t kind, const char *name, const char *secret,
                          const char *secret2, struct account_svc_answer *answer)
{
    int err;
    struct account_svc_request *r = new_request(kind, name, secret, secret2, &err);
    if (r == NULL) {
        memset(answer, 0, sizeof *answer);
        return err;
    }
    return ask(r, answer);
}

/* ------------------------------------------------- the functions -- */

uint32_t account_store_locked(void)
{
    struct account_svc_entry e;
    return directory_get("root", &e) ? e.flags & STORE_LOCKED : 0;
}

int account_recover_root(const char *password, uint32_t how)
{
    if (how != ACCOUNT_REQ_BY_RECOVERY_KEY && how != ACCOUNT_REQ_BY_RESCUE)
        return -EINVAL;
    if (!account_new_password_acceptable(password))
        return -EINVAL;
    int err;
    struct account_svc_request *r = new_request(ACCOUNT_REQ_RECOVER, "root", password, NULL,
                                                &err);
    if (r == NULL)
        return err;
    r->flags = how;
    struct account_svc_answer a;
    int64_t result = ask(r, &a);
    if (result == 0) {
        /* Root's key slot to the encrypted homes follows, as after any
         * new password of root's. */
        vault_password_changed("root", password);
        klog_warn("Accounts: recovered (%s): root has a new password; the damaged accounts "
                  "file stays kept aside", how == ACCOUNT_REQ_BY_RESCUE
                                            ? "at the rescue console" : "with the recovery key");
    }
    return (int)result;
}

int account_root_recovery_key_used(const char *key)
{
    if (account_store_locked() != 0)
        return account_recover_root(key, ACCOUNT_REQ_BY_RECOVERY_KEY);
    return account_set_password("root", key);
}

/*
 * The accounts are locked (the file damaged or unreadable; G8) and root's
 * "password" was refused: is it the encrypted homes' recovery key? Then
 * that is root's way back - as when the key opens a locked volume
 * (vault_before_password_check, which also ends in a recovery). 0 once
 * recovered; else the refusal to give.
 */
static int recover_with_key(const char *password)
{
    if (!vault_is_open())
        return -EACCES;                 /* (a locked volume was tried first) */
    int key = vault_recovery_key_check(password);
    if (key < 0)
        return key == -EAGAIN ? -EAGAIN : -EACCES;
    int err = account_recover_root(password, ACCOUNT_REQ_BY_RECOVERY_KEY);
    security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "root",
                   "the accounts file is damaged: recovered with the recovery key%s",
                   err == 0 ? "; root's password is now that key" : " - failed");
    if (err < 0)
        klog_fail("Accounts: the recovery key was right, but the recovery failed (%s)",
                  error_name(err));
    return err < 0 ? -EACCES : 0;
}

/* Could `name` be an account's login name at all: printable, no control
 * byte, within the size? Checked before any vault step (audit 8, K985):
 * the encrypted homes' recovery slot is named "\x01recovery" (block/
 * crypt.h), so a typed name of exactly those bytes went straight to that
 * slot with a guessing budget of its own, and opened the volume without
 * the recovery's record and its forced reset of root's password. A name
 * no account can have is refused before anything is tried (with the
 * same answer and wait as a wrong password). */
static int changes_refused(void);

static bool login_name_shape(const char *name)
{
    size_t n = strnlen(name, ACCOUNT_NAME_MAX);
    if (n == 0 || n >= ACCOUNT_NAME_MAX)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)name[i] < 0x20 || name[i] == 0x7f)
            return false;
    return true;
}

int account_check_password(const char *name, const char *password, struct cred *out)
{
    if (!login_name_shape(name))
        return -EACCES;
    /* Encrypted homes not open yet: this password opens them first (the
     * accounts are inside; session/vault.h). */
    int locked = vault_before_password_check(name, password);
    if (locked == -EACCES) {
        /* Not opened. An account made before `homes setup` that never
         * got a key (K157) is told so - but only when its password is
         * right by the accounts in memory, so a guesser learns nothing
         * about which names exist. (Asked for every refusal alike.) */
        struct account_svc_answer a;
        bool right = ask_simple(ACCOUNT_REQ_CHECK, name, password, NULL, &a) == 0;
        struct account_svc_entry e;
        if (right && directory_get(name, &e) && !(e.flags & ACCOUNT_ENTRY_SERVICE) &&
            e.uid == a.uid && vault_locked_without_key(name))
            return -ENOKEY;
        return -EACCES;
    }
    if (locked < 0)
        return locked == -EAGAIN ? -EAGAIN : -EACCES;
    struct account_svc_answer a;
    int64_t result = ask_simple(ACCOUNT_REQ_CHECK, name, password, NULL, &a);
    if (result == -EACCES && account_store_locked() != 0 && strcmp(name, "root") == 0) {
        /* Locked (G8): only the recovery key gets root back. */
        int recovered = recover_with_key(password);
        if (recovered < 0)
            return recovered;
        result = ask_simple(ACCOUNT_REQ_CHECK, name, password, NULL, &a);
    }
    if (result == -ENAMETOOLONG || result == -EINVAL)
        return -EACCES;                 /* no account has that name or password */
    if (result < 0)
        return (int)result;
    if (result != 0)
        return -EACCES;
    /* The yes was to our own question (ask matched it by number); the
     * identity is the directory's - the answer only has to agree. */
    struct account_svc_entry e;
    if (!directory_get(name, &e) || (e.flags & ACCOUNT_ENTRY_SERVICE) || e.uid != a.uid ||
        e.gid != a.gid) {
        klog_fail("Accounts: the account service said yes for '%s' as uid %u gid %u, which "
                  "the directory does not have: refused", name, a.uid, a.gid);
        security_event(SECURITY_EVENT_SERVICE, UID_ROOT, 0, ACCOUNTS_SERVICE_PROGRAM,
                       "a yes for '%s' with uid %u refused: not the directory's", name, a.uid);
        return -EACCES;
    }
    if (out != NULL)
        *out = (struct cred){ e.uid, e.gid, 0 };
    vault_password_known(name, password);   /* its key slot, the first time */
    return 0;
}

uint64_t account_wait_ms(const char *name)
{
    uint64_t locked = vault_wait_ms(name);
    struct account_svc_answer a;
    if (ask_simple(ACCOUNT_REQ_WAIT_MS, name, NULL, NULL, &a) < 0)
        return locked;
    uint64_t wait = a.wait_ms > 60000 ? 60000 : a.wait_ms;  /* (a broken answer can't hang us) */
    return wait > locked ? wait : locked;
}

int account_change_password(const char *name, const char *old_password,
                            const char *new_password)
{
    if (!account_new_password_acceptable(new_password))
        return -EINVAL;
    if (!login_name_shape(name))
        return -EACCES;
    /* Released: the old password is still checked first, so -EROFS keeps
     * its meaning for the forced change at the login screen (session.c
     * unsaved_change: "the old password was checked by then"). Answered
     * before the check, it let any old password log root in (audit 8
     * review). */
    int err = changes_refused();
    if (err < 0) {
        int checked = account_check_password(name, old_password, NULL);
        return checked < 0 ? checked : err;
    }
    int locked = vault_before_password_check(name, old_password);
    if (locked < 0)
        return locked == -EAGAIN ? -EAGAIN : -EACCES;
    struct account_svc_answer a;
    int64_t result = ask_simple(ACCOUNT_REQ_CHANGE, name, old_password, new_password, &a);
    if (result == -ENAMETOOLONG)
        return -EACCES;
    if (result == 0)
        vault_password_changed(name, new_password);
    return (int)result;
}

/* The kernel's account calls check who asks themselves, not only the
 * shell before them: only root makes and deletes accounts, and sets a
 * password other than its own. */
static bool caller_is_root(void)
{
    struct cred me = cred_current();
    return cred_is_root(&me);
}

/* While `homes release` has /home and /config in memory (audit 8, K986),
 * accountk keeps the accounts in memory only, and the encrypted homes
 * are locked and hidden: an account made, deleted or given a new password
 * then was told "done" and came back as it was at the next login - a
 * deleted person's account, home and key slot included. Refused instead,
 * with -EROFS ("the accounts can't be saved now"): `homes attach` or the
 * next login first. (Decision for the owner: refuse rather than queue the
 * change - a queued revocation that fails later is a silent one.) */
static int changes_refused(void)
{
    return homes_released() ? -EROFS : 0;
}

int account_create(const char *name, const char *password, uint32_t *uid_out)
{
    if (!caller_is_root())
        return -EPERM;
    if (!account_name_valid(name) || !account_new_password_acceptable(password))
        return -EINVAL;
    int err = changes_refused();
    if (err < 0)
        return err;
    struct account_svc_answer a;
    int64_t result = ask_simple(ACCOUNT_REQ_CREATE, name, password, NULL, &a);
    if (result == 0) {
        struct account_svc_entry e;
        uint32_t uid = directory_get(name, &e) ? e.uid : a.uid;
        if (uid_out != NULL)
            *uid_out = uid;
        agents_owner_new(uid);          /* a uid used before: agents again (K889) */
    }
    if (result == 0)
        vault_password_changed(name, password);  /* its key to the encrypted homes */
    return (int)result;
}

int account_delete(const char *name)
{
    if (!caller_is_root())
        return -EPERM;
    if (strcmp(name, "root") == 0)
        return -EPERM;
    /* The accounts file is inside the encrypted homes: while they are
     * locked, accountk has them in memory only, so a delete now would
     * not reach the file - the account would be back at the next login,
     * with its key slot (which only an open volume can remove). Refused
     * instead (G8): open the homes (log in), then delete. */
    if (vault_scan() && !vault_is_open())
        return -EBUSY;
    int refused = changes_refused();
    if (refused < 0)
        return refused;
    struct account_entry gone;
    bool known = account_by_name(name, &gone);
    struct account_svc_answer a;
    int64_t result = ask_simple(ACCOUNT_REQ_DELETE, name, NULL, NULL, &a);
    if (result == 0) {
        vault_account_deleted(name);
        /* Its agents go with it (K889): they act for this person only,
         * and the uid may be given to someone else later. */
        if (known)
            agents_owner_gone(gone.uid, cred_current().uid);
    }
    return result == -ENAMETOOLONG ? -ENOENT : (int)result;
}

int account_set_password(const char *name, const char *password)
{
    /* A new password meets the rule (K1435). One exception: root given
     * its built-in password back (a test, or a person putting it back) -
     * accountk stores it as the built-in one, which must be changed at
     * the next login, so it is never a usable well-known password. */
    if (!account_new_password_acceptable(password) &&
        !(strcmp(name, "root") == 0 && is_built_in(password)))
        return -EINVAL;
    int refused = changes_refused();
    if (refused < 0)
        return refused;
    if (!caller_is_root()) {
        struct account_svc_entry e;
        struct cred me = cred_current();
        if (!directory_get(name, &e) || e.uid != me.uid)
            return -EPERM;
    }
    struct account_svc_answer a;
    int64_t result = ask_simple(ACCOUNT_REQ_SET, name, password, NULL, &a);
    if (result == 0)
        vault_password_changed(name, password);
    return result == -ENAMETOOLONG ? -ENOENT : (int)result;
}

static int reload(bool keep)
{
    int err;
    struct account_svc_request *r = new_request(ACCOUNT_REQ_RELOAD, NULL, NULL, NULL, &err);
    if (r == NULL)
        return err;
    r->flags = keep ? ACCOUNT_REQ_STORE : 0;
    struct account_svc_answer a;
    return (int)ask(r, &a);
}

int accounts_set_store(const char *folder)
{
    mutex_lock(&store_lock);
    strlcpy(store_folder, folder != NULL ? folder : "", sizeof store_folder);
    store_refused = false;
    mutex_unlock(&store_lock);
    if (!accounts_service_attached())
        return 0;                       /* it hears at its attach */
    return reload(folder != NULL);
}

int accounts_store_refused(bool refused)
{
    mutex_lock(&store_lock);
    bool changed = store_folder[0] != '\0' || store_refused != refused;
    store_folder[0] = '\0';
    store_refused = refused;
    mutex_unlock(&store_lock);
    if (!changed || !accounts_service_attached())
        return 0;                       /* (it hears at its attach) */
    return reload(refused);
}

/* Whether accountk may use the store now: 0 (a store folder), -EROFS (a
 * system disk that takes no writes: K1022) or -ENODEV (memory only). */
static int store_gate(void)
{
    mutex_lock(&store_lock);
    int gate = store_folder[0] != '\0' ? 0 : store_refused ? -EROFS : -ENODEV;
    mutex_unlock(&store_lock);
    return gate;
}

int accounts_reload(void)
{
    return reload(accounts_persistent());
}

bool accounts_persistent(void)
{
    mutex_lock(&store_lock);
    bool kept = store_folder[0] != '\0';
    mutex_unlock(&store_lock);
    return kept;
}

void accounts_test_mode(bool on)
{
    __atomic_store_n(&test_mode, on, __ATOMIC_RELEASE);
}

bool accounts_in_test_mode(void)
{
    return __atomic_load_n(&test_mode, __ATOMIC_ACQUIRE);
}

/* ------------------------------------------------------ the operations -- */

static int64_t attach(struct process *me, uint64_t user_out)
{
    if (!me->account_service)
        return -EPERM;
    if (!user_range_ok(user_out, sizeof(struct account_svc_boot)))
        return -EFAULT;
    struct account_svc_boot boot;
    memset(&boot, 0, sizeof boot);
    if (store_gate() != -ENODEV)        /* (a refusing disk too: K1022) */
        boot.flags |= ACCOUNT_SVC_BOOT_STORE;
    if (__atomic_load_n(&test_mode, __ATOMIC_ACQUIRE))
        boot.flags |= ACCOUNT_SVC_BOOT_TEST;
    if (boot_weakening_option("test-keep-default-password"))
        boot.flags |= ACCOUNT_SVC_BOOT_KEEP_DEFAULT;
    bool reset_wanted = !reset_handed_over && boot_weakening_option("reset-root-password");

    uint64_t flags = spin_lock_irqsave(&service_lock);
    int64_t result = 0;
    if (service == me) {
        result = -EALREADY;
    } else if (service != NULL) {
        result = -EBUSY;
    } else {
        __atomic_store_n(&service, me, __ATOMIC_RELEASE);
        if (reset_wanted && !reset_handed_over) {
            reset_handed_over = true;
            boot.flags |= ACCOUNT_SVC_BOOT_RESET_ROOT;
        }
        if (rescue_pending)
            boot.flags |= ACCOUNT_SVC_BOOT_RESCUE;
        rescue_pending = false;
    }
    spin_unlock_irqrestore(&service_lock, flags);
    if (result < 0)
        return result;
    klog_info("Accounts: %s (pid %ld) is the account service", me->name, me->pid);
    return copy_to_user((void *)user_out, &boot, sizeof boot) < 0 ? -EFAULT : 0;
}

/* The oldest request not yet taken (service_lock held), or NULL. */
static struct slot *oldest_untaken_locked(void)
{
    struct slot *found = NULL;
    for (size_t i = 0; i < REQUEST_SLOTS; i++) {
        struct slot *s = &slots[i];
        if (s->used && !s->taken && !s->done && (found == NULL || s->id < found->id))
            found = s;
    }
    return found;
}

static int64_t wait_request(struct process *me, uint64_t user_out, uint64_t timeout_ms)
{
    if (!user_range_ok(user_out, sizeof(struct account_svc_request)))
        return -EFAULT;
    /* On the stack, not the heap: accountk spends its life in this wait,
     * and a heap block held only while it waits made every leak count
     * depend on whether it was in the wait at that moment (the fuzz
     * test's "one block more" with 4 processors). Wiped below, as before. */
    struct account_svc_request request;
    struct account_svc_request *copy = &request;
    uint64_t deadline = timeout_ms == TIMEOUT_FOREVER ? WAIT_FOREVER
                                                       : timer_deadline_ms(timeout_ms);
    int64_t result;
    uint64_t id = 0;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    for (;;) {
        if (service != me) {
            result = -EPERM;
            break;
        }
        struct slot *s = oldest_untaken_locked();
        if (s != NULL) {
            *copy = *s->request;
            /* The passwords leave the kernel now: no copy stays here. */
            secure_zero(s->request->secret, sizeof s->request->secret);
            secure_zero(s->request->secret2, sizeof s->request->secret2);
            s->taken = true;
            id = s->id;
            result = 0;
            break;
        }
        if (deadline != WAIT_FOREVER && timer_ticks() >= deadline) {
            result = -ETIMEDOUT;
            break;
        }
        if (wait_queue_wait_interruptible(&work_queue, &service_lock, deadline) == -EINTR) {
            result = -EINTR;
            break;
        }
    }
    spin_unlock_irqrestore(&service_lock, flags);
    if (result == 0 && copy_to_user((void *)user_out, copy, sizeof *copy) < 0) {
        /* (only an unmapped page) The passwords are gone: the request
         * can't be asked again, so it fails. */
        flags = spin_lock_irqsave(&service_lock);
        for (size_t i = 0; i < REQUEST_SLOTS; i++)
            if (slots[i].used && slots[i].id == id && !slots[i].done) {
                slots[i].answer.id = id;
                slots[i].answer.result = -EFAULT;
                slots[i].done = true;
                wait_queue_wake_all(&done_queue);
            }
        spin_unlock_irqrestore(&service_lock, flags);
        result = -EFAULT;
    }
    secure_zero(copy, sizeof *copy);
    return result;
}

/* The slot of request `id` that waits for its answer (lock held). */
static struct slot *waiting_slot_locked(uint64_t id)
{
    for (size_t i = 0; i < REQUEST_SLOTS; i++)
        if (slots[i].used && slots[i].taken && !slots[i].done && slots[i].id == id)
            return &slots[i];
    return NULL;
}

static int64_t answer(struct process *me, uint64_t user_in)
{
    struct account_svc_answer a;
    if (copy_from_user(&a, (const void *)user_in, sizeof a) < 0)
        return -EFAULT;
    if (a.result > 0 || a.result < -4095)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    int64_t result = -ENOENT;
    struct slot *s = service == me ? waiting_slot_locked(a.id) : NULL;
    if (service != me) {
        result = -EPERM;
    } else if (s != NULL) {
        uint32_t kind = s->request->kind;
        /* Only what each kind can have: an identity is checked by the
         * asker against the directory, the rest is cleared. */
        if (kind != ACCOUNT_REQ_CHECK && kind != ACCOUNT_REQ_CREATE)
            a.uid = a.gid = 0;
        if (kind != ACCOUNT_REQ_CHECK && kind != ACCOUNT_REQ_WAIT_MS)
            a.wait_ms = 0;
        s->answer = a;
        s->done = true;
        wait_queue_wake_all(&done_queue);
        result = 0;
    }
    spin_unlock_irqrestore(&service_lock, flags);
    return result;
}

/* Is `list` a directory the kernel can believe? See the ABI's PUBLISH. */
static bool publish_check(const struct account_svc_entry *list, size_t count)
{
    bool have_root = false;
    size_t services = 0;
    for (size_t i = 0; i < count; i++) {
        const struct account_svc_entry *e = &list[i];
        if (memchr(e->name, '\0', sizeof e->name) == NULL || e->reserved != 0 ||
            (e->flags & ~(ACCOUNT_ENTRY_DEFAULT_PASSWORD | ACCOUNT_ENTRY_MUST_CHANGE |
                          ACCOUNT_ENTRY_SERVICE | STORE_LOCKED)) != 0)
            return false;
        bool root = strcmp(e->name, "root") == 0;
        if (root) {
            if (e->uid != UID_ROOT || e->gid != GID_ROOT || (e->flags & ACCOUNT_ENTRY_SERVICE))
                return false;
            /* Locked (G8): one reason, and no password to be changed. */
            if ((e->flags & STORE_LOCKED) == STORE_LOCKED ||
                ((e->flags & STORE_LOCKED) &&
                 (e->flags & (ACCOUNT_ENTRY_DEFAULT_PASSWORD | ACCOUNT_ENTRY_MUST_CHANGE))))
                return false;
            have_root = true;
        } else {
            if (!account_name_valid(e->name) || e->gid != e->uid ||
                (e->flags & (ACCOUNT_ENTRY_DEFAULT_PASSWORD | ACCOUNT_ENTRY_MUST_CHANGE |
                             STORE_LOCKED)))
                return false;
            bool svc = (e->flags & ACCOUNT_ENTRY_SERVICE) != 0;
            if (svc) {
                /* Exactly the built-in ones: accountk can't add a service
                 * account, move one to another number or drop one. */
                if (!builtin_service(e->name, e->uid))
                    return false;
                services++;
            } else if (e->uid < ACCOUNT_SVC_PEOPLE_FIRST || e->uid > ACCOUNT_SVC_PEOPLE_LAST) {
                return false;
            }
        }
        for (size_t k = 0; k < i; k++)
            if (list[k].uid == e->uid || strcmp(list[k].name, e->name) == 0)
                return false;
    }
    return have_root && services == ACCOUNT_SVC_SERVICE_COUNT;
}

bool accounts_directory_acceptable(const struct account_svc_entry *list, size_t count)
{
    return count > 0 && count <= ACCOUNT_SVC_DIRECTORY_MAX && publish_check(list, count);
}

static int64_t publish(uint64_t user_list, uint64_t count)
{
    if (count == 0 || count > ACCOUNT_SVC_DIRECTORY_MAX)
        return -EINVAL;
    struct account_svc_entry *list = kmalloc(sizeof *list * ACCOUNT_SVC_DIRECTORY_MAX);
    if (list == NULL)
        return -ENOMEM;
    int64_t result = -EFAULT;
    if (copy_from_user(list, (const void *)user_list, sizeof *list * count) == 0) {
        result = -EINVAL;
        if (publish_check(list, count)) {
            /* People and root first, services after (account_at's order). */
            const struct account_svc_entry *sorted = list;
            static struct account_svc_entry ordered[ACCOUNT_SVC_DIRECTORY_MAX];
            uint64_t flags = spin_lock_irqsave(&directory_lock);
            size_t n = 0;
            for (int pass = 0; pass < 2; pass++)
                for (size_t i = 0; i < count; i++)
                    if (((sorted[i].flags & ACCOUNT_ENTRY_SERVICE) != 0) == (pass == 1))
                        ordered[n++] = sorted[i];
            memset(directory, 0, sizeof directory);
            memcpy(directory, ordered, sizeof *ordered * n);
            directory_count = n;
            spin_unlock_irqrestore(&directory_lock, flags);
            result = 0;
        }
    }
    kfree(list);
    return result;
}

static int64_t store_read(uint64_t user_out, uint64_t size)
{
    int gate = store_gate();
    if (gate < 0)
        return gate;
    if (!user_range_ok(user_out, size))
        return -EFAULT;
    void *data = NULL;
    size_t length = 0;
    int err = security_store_read(ACCOUNTS_FILE, ACCOUNT_SVC_FILE_MAX, &data, &length);
    if (err == -ENOENT && !accounts_persistent())
        return -ENODEV;
    /* No file, but a damaged one kept aside: still damaged, not a new
     * disk - accountk must not start again from root's built-in
     * password (G8, FAIL CLOSED). */
    if (err == -ENOENT && security_store_has_aside(ACCOUNTS_FILE))
        return -ESTALE;
    if (err < 0)
        return err;
    int64_t result = (int64_t)length;
    if (length > size)
        result = -EFBIG;
    else if (copy_to_user((void *)user_out, data, length) < 0)
        result = -EFAULT;
    secure_zero(data, length);
    kfree(data);
    return result;
}

static int64_t store_replace(uint64_t user_data, uint64_t size)
{
    if (size > ACCOUNT_SVC_FILE_MAX)
        return -EFBIG;
    int gate = store_gate();
    if (gate < 0)
        return gate;
    char *text = kmalloc(size > 0 ? size : 1);
    if (text == NULL)
        return -ENOMEM;
    int64_t result = -EFAULT;
    if (copy_from_user(text, (const void *)user_data, size) == 0) {
        result = security_store_replace(ACCOUNTS_FILE, text, size);
        if (result == -ENOENT)
            result = -ENODEV;           /* the store went away meanwhile */
        if (result < 0)
            klog_fail("Accounts: can't save them in the store: %s", error_name((int)result));
    }
    secure_zero(text, size);
    kfree(text);
    return result;
}

/* ACCOUNT_SVC_STORE_SET_ASIDE: the accounts file is damaged; it goes to
 * accounts.damaged-N, never written over (G8). */
static int64_t store_set_aside(void)
{
    int gate = store_gate();
    if (gate < 0)
        return gate;
    unsigned number = 0;
    int err = security_store_set_aside(ACCOUNTS_FILE, &number);
    if (err == -ENOENT && !accounts_persistent())
        return -ENODEV;
    if (err < 0)
        return err;
    security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "accounts",
                   "the accounts file is damaged: kept aside as %s.damaged-%u",
                   ACCOUNTS_FILE, number);
    return number;
}

/* ACCOUNT_SVC_STORE_SETTLE (K426): accountk's verdict on an unfinished
 * first save it was given. */
static int64_t store_settle(uint64_t whole)
{
    if (whole > 1)
        return -EINVAL;
    int gate = store_gate();
    if (gate < 0)
        return gate;
    unsigned number = 0;
    /* K498 (owner, 27 December 2026: fail closed): a cut first save is
     * damage, kept aside as accounts.damaged-N - root locked until a
     * recovery, never the built-in password. */
    int err = security_store_settle_damaged(ACCOUNTS_FILE, whole == 1, &number);
    if (err == 1 && whole == 0)
        security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "accounts",
                       "the accounts' first save was cut short: kept aside as %s.damaged-%u; "
                       "nobody can log in until a recovery", ACCOUNTS_FILE, number);
    return err;
}

/* ACCOUNT_SVC_STORE_READ_ASIDE (K427): the newest accounts.damaged-N,
 * so a recovery after a restart of accountk still keeps the whole lines
 * of the damaged file (accountk salvages them: every line checked as on
 * a read, abi/accountservice.h). Bounded like STORE_READ; wiped. */
static int64_t store_read_aside(uint64_t user_out, uint64_t size)
{
    int gate = store_gate();
    if (gate < 0)
        return gate;
    if (!user_range_ok(user_out, size))
        return -EFAULT;
    void *data = NULL;
    size_t length = 0;
    unsigned number = 0;
    int err = security_store_read_aside(ACCOUNTS_FILE, ACCOUNT_SVC_FILE_MAX, &data, &length,
                                        &number);
    if (err == -ENOENT && !accounts_persistent())
        return -ENODEV;
    if (err < 0)
        return err;
    int64_t result = (int64_t)length;
    if (length > size)
        result = -EFBIG;
    else if (copy_to_user((void *)user_out, data, length) < 0)
        result = -EFAULT;
    secure_zero(data, length);
    kfree(data);
    if (result >= 0)
        klog_info("Accounts: the account service read %s.damaged-%u back (%lu bytes) for "
                  "a recovery", ACCOUNTS_FILE, number, (uint64_t)length);
    return result;
}

static int64_t event(struct process *me, uint64_t user_in)
{
    struct account_svc_event e;
    if (copy_from_user(&e, (const void *)user_in, sizeof e) < 0)
        return -EFAULT;
    if (e.type != SECURITY_EVENT_LOGIN_FAILED && e.type != SECURITY_EVENT_PASSWORD_CHANGED &&
        e.type != SECURITY_EVENT_ACCOUNT && e.type != SECURITY_EVENT_RECOVERY)
        return -EINVAL;
    if (e.reserved != 0)
        return -EINVAL;                 /* the ABI's rule: reserved is 0 */
    e.who[sizeof e.who - 1] = '\0';
    e.text[sizeof e.text - 1] = '\0';
    /* Both go into the security log: no control characters in either
     * (a newline in a name would fake a log line; G4 review). */
    for (char *c = e.text; *c != '\0'; c++)
        if ((unsigned char)*c < 0x20 || *c == 0x7f)
            *c = '?';
    for (char *c = e.who; *c != '\0'; c++)
        if ((unsigned char)*c < 0x20 || *c == 0x7f)
            *c = '?';
    /* Who did it: whoever asked the request it is about. */
    uint32_t uid = UID_ROOT;
    int64_t pid = me->pid;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    struct slot *s = e.request_id != 0 ? waiting_slot_locked(e.request_id) : NULL;
    if (s != NULL) {
        uid = s->request->asker_uid;
        pid = s->request->asker_pid;
    }
    spin_unlock_irqrestore(&service_lock, flags);
    security_event(e.type, uid, pid, e.who, "%s", e.text);
    return 0;
}

/* ACCOUNT_SVC_KEEP / RECALL: bytes held for the next account service of
 * this boot (the waits after wrong passwords), never read by the kernel. */
static struct mutex keep_lock = MUTEX_INIT(keep_lock, "accounts keep");
static uint8_t     *kept;
static size_t       kept_size;

static int64_t keep(uint64_t user_data, uint64_t size)
{
    if (size > ACCOUNT_SVC_KEEP_MAX)
        return -EFBIG;
    uint8_t *copy = NULL;
    if (size > 0) {
        copy = kmalloc(size);
        if (copy == NULL)
            return -ENOMEM;
        if (copy_from_user(copy, (const void *)user_data, size) < 0) {
            kfree(copy);
            return -EFAULT;
        }
    }
    mutex_lock(&keep_lock);
    uint8_t *old = kept;
    size_t old_size = kept_size;
    kept = copy;
    kept_size = size;
    mutex_unlock(&keep_lock);
    if (old != NULL) {
        secure_zero(old, old_size);
        kfree(old);
    }
    return 0;
}

static int64_t recall(uint64_t user_out, uint64_t size)
{
    mutex_lock(&keep_lock);
    int64_t result = (int64_t)kept_size;
    if (kept_size > size)
        result = -EFBIG;
    else if (kept_size > 0 && copy_to_user((void *)user_out, kept, kept_size) < 0)
        result = -EFAULT;
    mutex_unlock(&keep_lock);
    return result;
}

int64_t accounts_service_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3)
{
    (void)a3;
    struct process *me = process_current();
    if (me == NULL)
        return -EPERM;
    if (op == ACCOUNT_SVC_ATTACH)
        return attach(me, a1);
    if (!is_service(me))
        return -EPERM;
    switch (op) {
    case ACCOUNT_SVC_WAIT:          return wait_request(me, a1, a2);
    case ACCOUNT_SVC_ANSWER:        return answer(me, a1);
    case ACCOUNT_SVC_PUBLISH:       return publish(a1, a2);
    case ACCOUNT_SVC_STORE_READ:    return store_read(a1, a2);
    case ACCOUNT_SVC_STORE_REPLACE: return store_replace(a1, a2);
    case ACCOUNT_SVC_EVENT:         return event(me, a1);
    case ACCOUNT_SVC_KEEP:          return keep(a1, a2);
    case ACCOUNT_SVC_RECALL:        return recall(a1, a2);
    case ACCOUNT_SVC_STORE_SET_ASIDE: return store_set_aside();
    case ACCOUNT_SVC_STORE_SETTLE:  return store_settle(a1);
    case ACCOUNT_SVC_STORE_READ_ASIDE: return store_read_aside(a1, a2);
    default:                        return -EINVAL;
    }
}

/* ------------------------------------------- the kernel's own start -- */

int accounts_service_start(bool rescue, uint64_t wait_ms)
{
    if (accounts_service_attached())
        return 0;
    const char *argv[] = { ACCOUNTS_SERVICE_PROGRAM };
    /* As its own service account, as initk starts it (K142). */
    struct cred own = { ACCOUNT_SVC_UID_ACCOUNTK, ACCOUNT_SVC_UID_ACCOUNTK, 0 };
    struct process *p;
    uint64_t flags = spin_lock_irqsave(&service_lock);
    rescue_pending = rescue;
    spin_unlock_irqrestore(&service_lock, flags);
    int err = process_spawn_as(ACCOUNTS_SERVICE_PROGRAM, argv, 1, NULL, "/",
                               SPAWN_ACCOUNT_SERVICE | SPAWN_NEW_GROUP | SPAWN_HOLD, &own, &p);
    if (err < 0)
        return err;
    uint64_t end = timer_uptime_ms() + wait_ms;
    while (!is_service(p) && !process_has_ended(p) && timer_uptime_ms() < end)
        thread_sleep_ms(5);
    bool attached = is_service(p);
    bool ended = process_has_ended(p);
    if (!attached && !ended)
        process_kill(p);                /* too slow: not a service to trust */
    process_release(p);                 /* nobody collects its exit code */
    process_put(p);
    if (attached)
        return 0;
    return ended ? -ECHILD : -ETIMEDOUT;
}
