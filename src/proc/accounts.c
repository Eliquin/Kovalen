/*
 * accounts.c - the user accounts and their passwords. See accounts.h.
 *
 * LOCKS
 *   accounts_lock (spinlock)  the table. Held only to copy in or out -
 *                             never across a hash or a file operation.
 *   store_lock (mutex)        one load or save at a time, and the
 *                             changes that end in a save (so two
 *                             `users create` can't interleave).
 * Order: store_lock, then the filesystem's lock, then accounts_lock (the
 * FAT driver asks account_home_owner() with its own lock held).
 */
#include "proc/accounts.h"
#include "fs/vfs.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/sha256.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "security/security.h"
#include "proc/process.h"
#include "boot/boot_info.h"

#define SALT_SIZE        16
#define HASH_SIZE        SHA256_SIZE
#define FILE_MAX         8192
#define MIN_ITERATIONS   1
#define MAX_ITERATIONS   10000000u

struct account {
    bool     used;
    bool     default_password;          /* root, password still "toor"  */
    uint32_t uid, gid;
    char     name[ACCOUNT_NAME_MAX];
    uint32_t iterations;
    uint8_t  salt[SALT_SIZE];
    uint8_t  hash[HASH_SIZE];
};

static struct spinlock accounts_lock = SPINLOCK_INIT("accounts");
static struct account  table[ACCOUNT_LIST_MAX];
static uint32_t        session_uid;             /* UID_ROOT: nobody in  */
static bool            test_mode;
static bool            reset_done;              /* reset-root-password used */

static struct mutex    store_lock = MUTEX_INIT(store_lock, "accounts store");
static char            store_folder[FILE_PATH_MAX];    /* "": memory only */

static const char *const reserved_names[] = {
    "root", "nobody", "login", "admin", "administrator", "system", "home", "user",
    "users", "guest", "settings",
};

/* ------------------------------------------------------------ helpers -- */

static uint32_t iterations_for_new(void)
{
    return test_mode ? 2 : ACCOUNT_ITERATIONS;
}

/* Lock held. */
static struct account *find_locked(const char *name)
{
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++)
        if (table[i].used && strcmp(table[i].name, name) == 0)
            return &table[i];
    return NULL;
}

static struct account *find_uid_locked(uint32_t uid)
{
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++)
        if (table[i].used && table[i].uid == uid)
            return &table[i];
    return NULL;
}

static void entry_of(const struct account *a, struct account_entry *out)
{
    memset(out, 0, sizeof *out);
    out->uid = a->uid;
    out->gid = a->gid;
    strlcpy(out->name, a->name, sizeof out->name);
    strlcpy(out->group, a->name, sizeof out->group);
    strlcpy(out->description,
            a->uid == UID_ROOT ? "The administrator: may change anything"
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

static void set_password(struct account *a, const char *password)
{
    a->default_password = false;
    a->iterations = iterations_for_new();
    random_bytes(a->salt, sizeof a->salt);
    pbkdf2_sha256(password, strlen(password), a->salt, sizeof a->salt, a->iterations,
                  a->hash, sizeof a->hash);
}

static void make_root(struct account *a)
{
    memset(a, 0, sizeof *a);
    a->used = true;
    a->default_password = true;
    a->uid = UID_ROOT;
    a->gid = GID_ROOT;
    strlcpy(a->name, "root", sizeof a->name);
}

static bool password_valid(const char *password)
{
    size_t n = strlen(password);
    if (n == 0 || n > ACCOUNT_PASSWORD_MAX)
        return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)password[i] < 0x20 || password[i] == 0x7f)
            return false;                   /* no control characters */
    return true;
}

bool account_name_valid(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n >= ACCOUNT_NAME_MAX)
        return false;
    if (!((name[0] >= 'a' && name[0] <= 'z') || name[0] == '_'))
        return false;
    for (size_t i = 1; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    for (size_t i = 0; i < sizeof reserved_names / sizeof reserved_names[0]; i++)
        if (strcmp(name, reserved_names[i]) == 0)
            return false;
    return true;
}

/* ------------------------------------------------------- the store -- */

static void hex_write(char *out, const uint8_t *bytes, size_t n)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[2 * n] = '\0';
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool hex_read(const char *text, size_t length, uint8_t *out, size_t n)
{
    if (length != 2 * n)
        return false;
    for (size_t i = 0; i < n; i++) {
        int hi = hex_digit(text[2 * i]), lo = hex_digit(text[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

static bool number_read(const char *text, size_t length, uint32_t *out)
{
    if (length == 0 || length > 10)
        return false;
    uint64_t value = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] < '0' || text[i] > '9')
            return false;
        value = value * 10 + (uint64_t)(text[i] - '0');
    }
    if (value > 0xffffffffull)
        return false;
    *out = (uint32_t)value;
    return true;
}

/*
 * Parse the file into `out` (ACCOUNT_LIST_MAX entries). Anything wrong
 * at all - a bad line, a repeated name or number, no root - rejects the
 * whole file: half a list of accounts is worse than none.
 */
static int parse_store(const char *text, size_t size, struct account *out)
{
    memset(out, 0, sizeof(struct account) * ACCOUNT_LIST_MAX);
    size_t count = 0;
    bool have_root = false;
    size_t i = 0;
    while (i < size) {
        size_t end = i;
        while (end < size && text[end] != '\n')
            end++;
        const char *line = text + i;
        size_t length = end - i;
        i = end + 1;
        if (length > 0 && line[length - 1] == '\r')
            length--;
        if (length == 0 || line[0] == '#')
            continue;
        /* Six fields. */
        const char *field[6];
        size_t field_length[6];
        size_t f = 0, start = 0;
        for (size_t k = 0; k <= length; k++) {
            if (k == length || line[k] == ':') {
                if (f == 6)
                    return -EINVAL;
                field[f] = line + start;
                field_length[f] = k - start;
                f++;
                start = k + 1;
            }
        }
        if (f != 6 || count == ACCOUNT_LIST_MAX)
            return -EINVAL;
        struct account *a = &out[count];
        if (field_length[0] == 0 || field_length[0] >= ACCOUNT_NAME_MAX)
            return -EINVAL;
        memcpy(a->name, field[0], field_length[0]);
        a->name[field_length[0]] = '\0';
        if (!number_read(field[1], field_length[1], &a->uid) ||
            !number_read(field[2], field_length[2], &a->gid))
            return -EINVAL;
        bool is_root = strcmp(a->name, "root") == 0;
        if (is_root != (a->uid == UID_ROOT) || (is_root && a->gid != GID_ROOT))
            return -EINVAL;
        if (!is_root && (!account_name_valid(a->name) || a->uid < ACCOUNT_FIRST_UID ||
                         a->uid >= UID_NOBODY || a->gid != a->uid))
            return -EINVAL;
        if (is_root && field_length[3] == 7 && memcmp(field[3], "default", 7) == 0) {
            if (field_length[4] != 0 || field_length[5] != 0)
                return -EINVAL;
            a->default_password = true;
        } else if (!number_read(field[3], field_length[3], &a->iterations) ||
                   a->iterations < MIN_ITERATIONS || a->iterations > MAX_ITERATIONS ||
                   !hex_read(field[4], field_length[4], a->salt, SALT_SIZE) ||
                   !hex_read(field[5], field_length[5], a->hash, HASH_SIZE)) {
            return -EINVAL;
        }
        for (size_t k = 0; k < count; k++)
            if (out[k].uid == a->uid || strcmp(out[k].name, a->name) == 0)
                return -EINVAL;
        a->used = true;
        have_root |= is_root;
        count++;
    }
    return have_root ? 0 : -EINVAL;
}

/* The table as the file's text. Returns its length. */
static size_t format_store(const struct account *accounts, char *out, size_t size)
{
    size_t n = (size_t)ksnprintf(out, size,
                                 "# LearnOS accounts - written by the kernel (users, passwd).\n"
                                 "# name:uid:gid:iterations:salt:PBKDF2-HMAC-SHA256\n");
    for (size_t i = 0; i < ACCOUNT_LIST_MAX && n < size; i++) {
        const struct account *a = &accounts[i];
        if (!a->used)
            continue;
        if (a->default_password) {
            n += (size_t)ksnprintf(out + n, size - n, "%s:%u:%u:default::\n", a->name,
                                   a->uid, a->gid);
        } else {
            char salt[2 * SALT_SIZE + 1], hash[2 * HASH_SIZE + 1];
            hex_write(salt, a->salt, SALT_SIZE);
            hex_write(hash, a->hash, HASH_SIZE);
            n += (size_t)ksnprintf(out + n, size - n, "%s:%u:%u:%u:%s:%s\n", a->name, a->uid,
                                   a->gid, a->iterations, salt, hash);
        }
    }
    return n < size ? n : size;
}

/* Run as root (the store is root's), if this thread can switch. */
static struct cred as_root(bool *switched)
{
    *switched = cred_can_switch();
    return *switched ? cred_set_current(CRED_ROOT) : CRED_ROOT;
}

/*
 * store_lock held. Write `accounts` to the store. The security service
 * writes it (the whole file to "accounts.new", then renamed over
 * "accounts"); if the service is not running, the kernel does the same
 * itself (security/store.c) - and while LearnOS runs, nobody else may
 * change the file at all, root's programs included.
 */
static int save_locked(const struct account *accounts)
{
    if (store_folder[0] == '\0')
        return 0;
    char *text = kmalloc(FILE_MAX);
    if (text == NULL)
        return -ENOMEM;
    size_t length = format_store(accounts, text, FILE_MAX);
    int err = security_store_replace(ACCOUNTS_FILE, text, length);
    secure_zero(text, FILE_MAX);
    kfree(text);
    if (err < 0)
        klog_fail("Accounts: can't save them in %s: %s", store_folder, error_name(err));
    return err;
}

/* store_lock held. Read the store into the table. -ENOENT: no file. */
static int load_locked(void)
{
    if (store_folder[0] == '\0')
        return -ENOENT;
    char path[FILE_PATH_MAX];
    bool switched;
    struct cred old = as_root(&switched);
    void *data = NULL;
    size_t size = 0;
    int err = 0;
    static const char *const names[] = { ACCOUNTS_FILE, ACCOUNTS_FILE ".new" };
    for (size_t i = 0; i < 2; i++) {
        if ((size_t)ksnprintf(path, sizeof path, "%s/%s", store_folder, names[i]) >= sizeof path) {
            err = -ENAMETOOLONG;
            break;
        }
        err = vfs_read_whole(path, FILE_MAX, &data, &size);
        if (err != -ENOENT)
            break;
    }
    if (switched)
        cred_set_current(old);
    if (err < 0)
        return err;

    struct account *parsed = kmalloc(sizeof(struct account) * ACCOUNT_LIST_MAX);
    if (parsed == NULL) {
        kfree(data);
        return -ENOMEM;
    }
    err = parse_store(data, size, parsed);
    secure_zero(data, size);
    kfree(data);
    if (err == 0) {
        uint64_t flags = spin_lock_irqsave(&accounts_lock);
        memcpy(table, parsed, sizeof table);
        spin_unlock_irqrestore(&accounts_lock, flags);
    } else {
        klog_fail("Accounts: %s is damaged; using the accounts in memory", path);
    }
    secure_zero(parsed, sizeof(struct account) * ACCOUNT_LIST_MAX);
    kfree(parsed);
    return err;
}

/* A copy of the table (store_lock held, for a change and a save). */
static void snapshot(struct account *out)
{
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    memcpy(out, table, sizeof table);
    spin_unlock_irqrestore(&accounts_lock, flags);
}

static void install(const struct account *accounts)
{
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    memcpy(table, accounts, sizeof table);
    spin_unlock_irqrestore(&accounts_lock, flags);
}

/* store_lock held: save the changed copy, and only then make it the
 * table - a change that can't be kept doesn't happen. */
static int commit_locked(struct account *changed)
{
    int err = save_locked(changed);
    if (err == 0)
        install(changed);
    return err;
}

void accounts_init(void)
{
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    memset(table, 0, sizeof table);
    make_root(&table[0]);
    session_uid = UID_ROOT;
    spin_unlock_irqrestore(&accounts_lock, flags);
}

/*
 * store_lock held. The recovery for a forgotten root password (security.h):
 * the boot option "reset-root-password", which only someone at the
 * keyboard can give (in the boot menu, before the kernel starts), puts
 * root's built-in password back - to be changed at the next login. Once
 * per boot.
 */
static void reset_root_if_asked_locked(void)
{
    if (reset_done || !boot_cmdline_has("reset-root-password"))
        return;
    reset_done = true;
    struct account copy[ACCOUNT_LIST_MAX];
    snapshot(copy);
    int err = -ENOENT;
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++)
        if (copy[i].used && copy[i].uid == UID_ROOT) {
            if (copy[i].default_password) {
                err = 0;
                break;
            }
            make_root(&copy[i]);
            err = commit_locked(copy);
            break;
        }
    secure_zero(copy, sizeof copy);
    if (err == 0) {
        klog_warn("Accounts: root's password was reset to the built-in one by the boot "
                  "option reset-root-password; it must be changed at the next login");
        security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "boot",
                       "reset-root-password: root has the built-in password again");
    } else {
        klog_fail("Accounts: reset-root-password: can't save the change (%s)", error_name(err));
    }
}

int accounts_set_store(const char *folder)
{
    mutex_lock(&store_lock);
    strlcpy(store_folder, folder != NULL ? folder : "", sizeof store_folder);
    int err = 0;
    if (folder != NULL) {
        err = load_locked();
        if (err == 0) {
            klog_ok("Accounts: read from %s", folder);
            reset_root_if_asked_locked();
        } else if (err == -ENOENT) {
            struct account copy[ACCOUNT_LIST_MAX];
            snapshot(copy);
            err = save_locked(copy);
            secure_zero(copy, sizeof copy);
            if (err == 0)
                klog_ok("Accounts: kept in %s from now on", folder);
        }
    }
    mutex_unlock(&store_lock);
    return err;
}

int accounts_reload(void)
{
    mutex_lock(&store_lock);
    int err = load_locked();
    mutex_unlock(&store_lock);
    return err;
}

bool accounts_persistent(void)
{
    mutex_lock(&store_lock);
    bool kept = store_folder[0] != '\0';
    mutex_unlock(&store_lock);
    return kept;
}

/* ---------------------------------------------------------- passwords -- */

/* Who is asking, for the security log. */
static void caller(uint32_t *uid, int64_t *pid)
{
    struct process *me = process_current();
    struct cred c = me != NULL ? process_cred(me) : cred_current();
    *uid = c.uid;
    *pid = me != NULL ? process_pid(me) : 0;
}

uint64_t account_wait_ms(const char *name)
{
    return throttle_wait_ms(name);
}

int account_check_password(const char *name, const char *password, struct cred *out)
{
    /* The wait after wrong passwords (S10, security/throttle.c): a try
     * that comes too early is not even looked at. */
    if (throttle_begin(name) > 0)
        return -EAGAIN;     /* (from here on, every way out reports back) */
    struct account a;
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    struct account *found = find_locked(name);
    bool exists = found != NULL;
    if (exists)
        a = *found;
    spin_unlock_irqrestore(&accounts_lock, flags);

    size_t length = strlen(password);
    bool ok;
    if (exists && a.default_password) {
        /* Same work as a real check, then the plain comparison. */
        uint8_t ignored[HASH_SIZE];
        pbkdf2_sha256(password, length, "learnos-default", 15, iterations_for_new(),
                      ignored, sizeof ignored);
        size_t n = sizeof ACCOUNT_DEFAULT_ROOT_PASSWORD - 1;
        ok = length == n && constant_time_equal(password, ACCOUNT_DEFAULT_ROOT_PASSWORD, n);
    } else {
        if (!exists) {
            /* No such account: do the same work against a made-up one. */
            memset(&a, 0, sizeof a);
            a.iterations = iterations_for_new();
        }
        uint8_t hash[HASH_SIZE];
        pbkdf2_sha256(password, length, a.salt, sizeof a.salt, a.iterations, hash,
                      sizeof hash);
        ok = constant_time_equal(hash, a.hash, sizeof hash) && exists;
        secure_zero(hash, sizeof hash);
    }
    if (ok) {
        throttle_succeeded(name);
        if (out != NULL)
            *out = (struct cred){ a.uid, a.gid };
    }
    secure_zero(&a, sizeof a);
    if (ok)
        return 0;
    uint64_t wait = throttle_failed(name);
    uint32_t uid;
    int64_t pid;
    caller(&uid, &pid);
    /* An unknown name is not written down: it is often a password typed
     * into the name field. */
    if (wait == 0)                      /* the waits are off (test mode) */
        security_event(SECURITY_EVENT_LOGIN_FAILED, uid, pid,
                       exists ? name : "(unknown name)", "wrong password");
    else
        security_event(SECURITY_EVENT_LOGIN_FAILED, uid, pid,
                       exists ? name : "(unknown name)", "wrong password; next try in %lu s%s",
                       wait / 1000, wait >= SECURITY_THROTTLE_MAX_MS ? " (the longest wait)" : "");
    return -EACCES;
}

int account_create(const char *name, const char *password, uint32_t *uid_out)
{
    if (!account_name_valid(name) || !password_valid(password))
        return -EINVAL;
    mutex_lock(&store_lock);
    struct account copy[ACCOUNT_LIST_MAX];
    snapshot(copy);
    int err = 0;
    struct account *slot = NULL;
    uint32_t uid = ACCOUNT_FIRST_UID;
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++) {
        if (!copy[i].used) {
            if (slot == NULL)
                slot = &copy[i];
            continue;
        }
        if (strcmp(copy[i].name, name) == 0)
            err = -EEXIST;
        if (copy[i].uid >= uid)
            uid = copy[i].uid + 1;
    }
    if (err == 0 && slot == NULL)
        err = -ENOSPC;
    if (err == 0 && uid >= UID_NOBODY)
        err = -ENOSPC;
    if (err == 0) {
        memset(slot, 0, sizeof *slot);
        slot->used = true;
        slot->uid = uid;
        slot->gid = uid;
        strlcpy(slot->name, name, sizeof slot->name);
        set_password(slot, password);
        err = commit_locked(copy);
    }
    secure_zero(copy, sizeof copy);
    mutex_unlock(&store_lock);
    if (err == 0) {
        uint32_t who;
        int64_t pid;
        caller(&who, &pid);
        security_event(SECURITY_EVENT_ACCOUNT, who, pid, name, "account created (uid %u)", uid);
        if (uid_out != NULL)
            *uid_out = uid;
    }
    return err;
}

int account_delete(const char *name)
{
    if (strcmp(name, "root") == 0)
        return -EPERM;
    mutex_lock(&store_lock);
    struct account copy[ACCOUNT_LIST_MAX];
    snapshot(copy);
    int err = -ENOENT;
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++)
        if (copy[i].used && strcmp(copy[i].name, name) == 0) {
            memset(&copy[i], 0, sizeof copy[i]);
            err = commit_locked(copy);
            break;
        }
    secure_zero(copy, sizeof copy);
    mutex_unlock(&store_lock);
    if (err == 0) {
        uint32_t who;
        int64_t pid;
        caller(&who, &pid);
        security_event(SECURITY_EVENT_ACCOUNT, who, pid, name, "account deleted");
    }
    return err;
}

int account_set_password(const char *name, const char *password)
{
    if (!password_valid(password))
        return -EINVAL;
    mutex_lock(&store_lock);
    struct account copy[ACCOUNT_LIST_MAX];
    snapshot(copy);
    int err = -ENOENT;
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++)
        if (copy[i].used && strcmp(copy[i].name, name) == 0) {
            set_password(&copy[i], password);
            err = commit_locked(copy);
            break;
        }
    secure_zero(copy, sizeof copy);
    mutex_unlock(&store_lock);
    if (err == 0) {
        uint32_t who;
        int64_t pid;
        caller(&who, &pid);
        security_event(SECURITY_EVENT_PASSWORD_CHANGED, who, pid, name, "password changed");
    }
    return err;
}

bool account_new_password_acceptable(const char *password)
{
    size_t n = strlen(password);
    size_t d = sizeof ACCOUNT_DEFAULT_ROOT_PASSWORD - 1;
    return password_valid(password) && n >= LOGIN_NEW_PASSWORD_MIN &&
           !(n == d && memcmp(password, ACCOUNT_DEFAULT_ROOT_PASSWORD, d) == 0);
}

bool account_must_change_password(const char *name)
{
    if (strcmp(name, "root") != 0 || !account_root_password_is_default())
        return false;
    /* Scripted tests' boot entries only; never in the ISO people boot.
     * See accounts.h. */
    return !boot_cmdline_has("test-keep-default-password");
}

int account_change_password(const char *name, const char *old_password,
                            const char *new_password)
{
    int err = account_check_password(name, old_password, NULL);
    if (err < 0)
        return err;
    if (!account_new_password_acceptable(new_password))
        return -EINVAL;
    return account_set_password(name, new_password);
}

bool account_root_password_is_default(void)
{
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    struct account *root = find_uid_locked(UID_ROOT);
    bool result = root != NULL && root->default_password;
    spin_unlock_irqrestore(&accounts_lock, flags);
    return result;
}

void accounts_test_mode(bool on)
{
    test_mode = on;
    throttle_test_enable(!on);
    if (on)
        throttle_test_reset();
}

/* ------------------------------------------------------------- lookup -- */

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
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    struct account *a = find_locked(wanted);
    uint32_t uid = a != NULL ? a->uid : UID_ROOT;
    spin_unlock_irqrestore(&accounts_lock, flags);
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
    size_t n = 0;
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    for (size_t i = 0; i < ACCOUNT_LIST_MAX; i++)
        n += table[i].used;
    spin_unlock_irqrestore(&accounts_lock, flags);
    return n;
}

bool account_at(size_t n, struct account_entry *out)
{
    bool found = false;
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    for (size_t i = 0; i < ACCOUNT_LIST_MAX && !found; i++)
        if (table[i].used && n-- == 0) {
            entry_of(&table[i], out);
            found = true;
        }
    spin_unlock_irqrestore(&accounts_lock, flags);
    return found;
}

bool account_by_name(const char *name, struct account_entry *out)
{
    if (strcmp(name, "nobody") == 0) {
        nobody_entry(out);
        return true;
    }
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    struct account *a = find_locked(name);
    if (a != NULL)
        entry_of(a, out);
    spin_unlock_irqrestore(&accounts_lock, flags);
    return a != NULL;
}

bool account_by_uid(uint32_t uid, struct account_entry *out)
{
    if (uid == UID_NOBODY) {
        nobody_entry(out);
        return true;
    }
    uint64_t flags = spin_lock_irqsave(&accounts_lock);
    struct account *a = find_uid_locked(uid);
    if (a != NULL)
        entry_of(a, out);
    spin_unlock_irqrestore(&accounts_lock, flags);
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
