/*
 * vault.c - the encrypted homes volume. See vault.h.
 *
 * STATE
 *   found     the partition with a READY header, by NAME (found_name,
 *             found_known), or none
 *   found_id  its volume id
 * No reference to that disk is kept between uses (K495): one kept for as
 * long as /home was in memory meant a USB disk with a ready volume could
 * not be removed ("waiting for 1 reference"). found_get takes one for a
 * use, after checking the disk under that name still holds that volume;
 * a disk that went is forgotten there, and in vault_scan.
 *   volume    the open volume, or NULL
 *   failures  wrong passwords since the volume last opened (for
 *             `homes status`); the WAITS are per name (below)
 * `state_lock` guards these and is never held while calling out (storage,
 * homes, the accounts); `work_lock` serialises the long operations
 * (opening, slot changes, setup) and is taken first.
 *
 * Lock order: work_lock, then storage's and homes' locks (through the
 * calls), then state_lock briefly.
 */
#include "session/vault.h"
#include "session/homes.h"
#include "session/session.h"
#include "block/crypt.h"
#include "block/block.h"
#include "fs/vfs.h"
#include "fs/tree.h"
#include "fs/ext4.h"
#include "fs/storage.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "security/security.h"
#include "proc/process.h"
#include "abi/file.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "lib/sha256.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/path_join.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "lib/panic.h"
#include "test/ktest.h"
#include <stdarg.h>

#define MAX_DEVICES   64
#define MAX_DEPTH     32
#define COPY_CHUNK    (64u * 1024)

static struct mutex work_lock = MUTEX_INIT(work_lock, "vault work");
static struct mutex state_lock = MUTEX_INIT(state_lock, "vault state");
static bool found_known;
static char found_name[BLOCK_NAME_MAX];
static uint64_t found_generation;       /* block_generation() when last seen */
static uint8_t found_id[16];
static struct crypt_volume *volume;
/* `homes setup` runs (under work_lock, minutes: the copy of every home):
 * the volume is open but not ready (audit 8, K993). A password check then
 * goes on without the vault (there is nothing of it to open), instead of
 * waiting the whole copy for work_lock - before, a person who locked the
 * screen during a setup could not unlock until it ended. Under
 * state_lock. */
static bool setting_up;
static uint32_t failures;
static bool hidden;                     /* vault_test_forget, vault_lock(forget):
                                         * not looked for */
static bool closing;                    /* vault_lock: not /home's place now */
static bool root_has_recovery_key;      /* root's password is the recovery key
                                         * (as of root's last right password) */

/* ------------------------------------------------------------ helpers -- */

static uint32_t iterations(void)
{
    return accounts_in_test_mode() ? CRYPT_MIN_ITERATIONS : 0;
}

static void id_text(const uint8_t id[16], char out[33])
{
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[2 * i] = digits[id[i] >> 4];
        out[2 * i + 1] = digits[id[i] & 15];
    }
    out[32] = '\0';
}

/* A person (root or uid 1000+), not a service account. */
static bool is_person(const char *name)
{
    struct account_entry e;
    if (!account_by_name(name, &e))
        return false;
    return e.uid == UID_ROOT || (e.uid >= ACCOUNT_FIRST_UID && e.uid != UID_NOBODY);
}

/* Devices a homes volume may be on: not our own volumes, not a disk being
 * changed. */
static bool candidate(struct block_device *dev)
{
    return dev->ops != NULL ? strncmp(dev->name, "crypt", 5) != 0 && !dev->claimed
                            : !block_claimed(dev);
}

/*
 * Look at every disk and partition for a header. The first READY one goes
 * to *ready_out (with a reference); if `id` is given, *unfinished_out
 * says whether a header with that id that is NOT ready is there.
 */
static void scan_devices(struct block_device **ready_out, uint8_t ready_id[16],
                         const uint8_t *id, bool *unfinished_out)
{
    struct block_device **devices = kmalloc(MAX_DEVICES * sizeof *devices);
    if (ready_out != NULL)
        *ready_out = NULL;
    if (unfinished_out != NULL)
        *unfinished_out = false;
    if (devices == NULL)
        return;
    size_t count = block_get_all(devices, MAX_DEVICES);
    for (size_t i = 0; i < count; i++) {
        struct block_device *dev = devices[i];
        bool ready = false;
        uint8_t this_id[16];
        if (!candidate(dev) || !crypt_probe(dev, &ready, this_id))
            continue;
        if (ready && ready_out != NULL && *ready_out == NULL) {
            block_hold(dev);
            *ready_out = dev;
            memcpy(ready_id, this_id, 16);
        }
        if (!ready && id != NULL && unfinished_out != NULL && memcmp(id, this_id, 16) == 0)
            *unfinished_out = true;
    }
    block_put_all(devices, count);
    kfree(devices);
}

/* ---------------------------------------------------------- finding -- */

/* state_lock held: forget the found partition (it went, or the vault
 * let it go). */
static void forget_found_locked(void)
{
    found_known = false;
    memset(found_name, 0, sizeof found_name);
    memset(found_id, 0, sizeof found_id);
}

/* state_lock held: remember `dev` (READY, volume `id`) as the found one. */
static void remember_found_locked(const struct block_device *dev, const uint8_t id[16])
{
    found_known = true;
    strlcpy(found_name, dev->name, sizeof found_name);
    memcpy(found_id, id, 16);
    found_generation = block_generation();
}

/*
 * The found partition for one use, referenced (the caller block_puts it),
 * if it is still there under its name, a candidate, and holds a READY
 * header with the same volume id; NULL otherwise (with `hidden`, or no
 * volume found). A disk that went, or now holds something else, is
 * forgotten (K495); one claimed for a moment (being formatted) is not
 * used now and stays known. state_lock not held; the header is read from
 * the disk (a few sectors), so this is for the uses, not vault_scan.
 */
static struct block_device *found_get(void)
{
    char name[BLOCK_NAME_MAX];
    uint8_t id[16];
    mutex_lock(&state_lock);
    bool known = found_known && !hidden;
    strlcpy(name, found_name, sizeof name);
    memcpy(id, found_id, 16);
    mutex_unlock(&state_lock);
    if (!known)
        return NULL;
    struct block_device *dev = block_get(name);
    if (dev != NULL && !candidate(dev)) {
        block_put(dev);
        return NULL;                    /* claimed now: not used, still known */
    }
    if (dev != NULL) {
        /* A read that fails is not "the disk changed": crypt_probe answers
         * false for both, so read the header's first sector first. On an
         * error the volume stays known and isn't used now, and a login
         * then waits instead of going on without the homes (review of
         * K495). */
        uint8_t sector[512];
        int err = block_read(dev, 0, 1, sector);
        secure_zero(sector, sizeof sector);
        if (err < 0) {
            block_put(dev);
            klog_warn("Homes: %s can't be read now (%d): not used, still known", name, err);
            return NULL;
        }
    }
    bool ready = false;
    uint8_t this_id[16];
    uint64_t generation = block_generation();
    if (dev != NULL && crypt_probe(dev, &ready, this_id) && ready &&
        memcmp(this_id, id, 16) == 0) {
        mutex_lock(&state_lock);
        if (found_known && strcmp(found_name, name) == 0)
            found_generation = generation;
        mutex_unlock(&state_lock);
        return dev;
    }
    if (dev != NULL)
        block_put(dev);
    mutex_lock(&state_lock);
    bool same = found_known && strcmp(found_name, name) == 0 && memcmp(found_id, id, 16) == 0;
    if (same)
        forget_found_locked();
    mutex_unlock(&state_lock);
    if (same)
        klog_info("Homes: %s no longer holds the encrypted homes (the disk went, or was "
                  "changed): forgotten", name);
    return NULL;
}

static bool test_ignoring;               /* vault_test_ignore_volumes      */

void vault_test_ignore_volumes(bool on)
{
    KASSERT(ktest_is_running());
    mutex_lock(&state_lock);
    test_ignoring = on;
    mutex_unlock(&state_lock);
}

bool vault_scan(void)
{
    mutex_lock(&state_lock);
    bool open = volume != NULL, hide = hidden || test_ignoring;
    bool known = found_known && found_generation == block_generation();
    bool look = found_known && !known;
    mutex_unlock(&state_lock);
    if (hide)
        return false;
    if (open || known)
        return true;
    /* Known, but a disk came or went since (block_generation): is it still
     * there, with the same volume? found_get reads its header, and
     * forgets it if not (K495: no reference is kept to notice it by). */
    if (look) {
        struct block_device *dev = found_get();
        if (dev != NULL) {
            block_put(dev);
            return true;
        }
        mutex_lock(&state_lock);
        bool still = found_known;       /* (claimed for a moment: still known) */
        mutex_unlock(&state_lock);
        if (still)
            return true;
    }
    struct block_device *dev;
    uint8_t id[16];
    scan_devices(&dev, id, NULL, NULL);
    if (dev == NULL)
        return false;
    mutex_lock(&state_lock);
    bool keep = !found_known && volume == NULL;
    if (keep)
        remember_found_locked(dev, id);
    mutex_unlock(&state_lock);
    if (keep) {
        char text[33];
        id_text(id, text);
        klog_info("Homes: %s holds the encrypted homes (volume %.8s): they open when someone "
                  "logs in", dev->name, text);
    }
    block_put(dev);                     /* no reference kept (K495) */
    return true;
}

bool vault_present(void)
{
    mutex_lock(&state_lock);
    bool present = found_known || volume != NULL;
    mutex_unlock(&state_lock);
    return present;
}

bool vault_is_open(void)
{
    mutex_lock(&state_lock);
    bool open = volume != NULL;
    mutex_unlock(&state_lock);
    return open;
}

bool vault_ready_open(void)
{
    mutex_lock(&state_lock);
    struct crypt_volume *v = closing ? NULL : volume;
    mutex_unlock(&state_lock);
    if (v == NULL)
        return false;
    struct crypt_info info;
    crypt_get_info(v, &info);
    return info.ready;
}

/* ---------------------------------------------------------- opening -- */

/* Mount the open volume at /vault (work_lock held). */
static int mount_volume(struct crypt_volume *v)
{
    struct cred saved = cred_begin_system_work();
    int err = storage_mount(crypt_device(v), VAULT_PATH, NULL);
    cred_end_system_work(saved);
    if (err < 0)
        klog_fail("Homes: the encrypted homes opened but can't be mounted (%s)",
                  error_name(err));
    return err;
}

/*
 * THE WAIT AFTER WRONG PASSWORDS, PER NAME (G8; as accountk's throttle,
 * user/programs/accountk/throttle.c). Until G8 there was one count for
 * the whole volume: anyone typing wrong passwords for a made-up name made
 * everyone - the owner too - wait. Now each name has its own record,
 * found by a keyed digest of the name (HMAC-SHA-256, a key chosen at the
 * first use), never the name itself: what is typed as a name is often a
 * password typed into the wrong field.
 *   - none for the first three wrong ones, then 1, 2, 4 ... s, at most a
 *     minute; forgotten after FORGET_MS without a wrong one, and when the
 *     name opens the volume;
 *   - the table can fill up with made-up names. A record whose wait still
 *     runs is never taken; otherwise the one that failed longest ago is,
 *     but its count goes into one of WAIT_BUCKETS records (by its digest:
 *     the larger count and the later time win), and a name that gets a
 *     new record starts from its bucket - so pushing "root" out gives it
 *     back no free tries. When every record is in a running wait, a new
 *     name uses its bucket directly. Sharing a bucket only ever slows a
 *     guesser down.
 * The same record counts a recovery key tried for root while the volume
 * is open (vault_recovery_key_check).
 */
#define WAIT_NAMES      32
#define WAIT_BUCKETS    16
#define WAIT_FREE       3
#define WAIT_MAX_MS     60000
#define FORGET_MS       (15ull * 60 * 1000)

struct wait_record {
    uint32_t failures;
    uint64_t next_try_ms;
    uint64_t last_ms;                   /* the last wrong one             */
};

struct name_wait {
    bool    used;
    uint8_t id[SHA256_SIZE];
    struct wait_record r;
};

/* --- under state_lock --- */
static struct name_wait   waits[WAIT_NAMES];
static struct wait_record buckets[WAIT_BUCKETS];
static uint8_t            wait_key[32];
static bool               have_wait_key;

static void name_id(const char *name, uint8_t id[SHA256_SIZE])
{
    if (!have_wait_key) {
        random_bytes(wait_key, sizeof wait_key);
        have_wait_key = true;
    }
    hmac_sha256(wait_key, sizeof wait_key, name, strnlen(name, 256), id);
}

/* A record nobody needs any more counts as nothing. */
static void forget_if_old(struct wait_record *r, uint64_t now)
{
    if (r->failures > 0 && now >= r->last_ms + FORGET_MS && now >= r->next_try_ms)
        memset(r, 0, sizeof *r);
}

static void fold(struct wait_record *into, const struct wait_record *r)
{
    if (r->failures > into->failures)
        into->failures = r->failures;
    if (r->next_try_ms > into->next_try_ms)
        into->next_try_ms = r->next_try_ms;
    if (r->last_ms > into->last_ms)
        into->last_ms = r->last_ms;
}

/* state_lock held: `name`'s record; with `make`, one is found for it (see
 * above), else NULL when it has none. */
static struct wait_record *wait_of_locked(const char *name, bool make, uint64_t now)
{
    uint8_t id[SHA256_SIZE];
    name_id(name, id);
    struct wait_record *bucket = &buckets[id[0] % WAIT_BUCKETS];
    forget_if_old(bucket, now);
    struct name_wait *free_one = NULL, *oldest = NULL;
    for (size_t i = 0; i < WAIT_NAMES; i++) {
        struct name_wait *w = &waits[i];
        if (w->used) {
            forget_if_old(&w->r, now);
            if (memcmp(w->id, id, sizeof id) == 0)
                return &w->r;
            if (w->r.next_try_ms <= now && (oldest == NULL || w->r.last_ms < oldest->r.last_ms))
                oldest = w;
        } else if (free_one == NULL) {
            free_one = w;
        }
    }
    if (!make)
        return bucket->failures > 0 ? bucket : NULL;
    struct name_wait *w = free_one != NULL ? free_one : oldest;
    if (w == NULL)
        return bucket;                  /* every record in a running wait */
    if (w->used)
        fold(&buckets[w->id[0] % WAIT_BUCKETS], &w->r);
    w->used = true;
    memcpy(w->id, id, sizeof id);
    w->r = *bucket;                     /* starts where its bucket is */
    return &w->r;
}

static void forget_all_waits_locked(void)
{
    memset(waits, 0, sizeof waits);
    memset(buckets, 0, sizeof buckets);
}

/* state_lock held: how long `name` must still wait. */
static uint64_t wait_ms_locked(const char *name, uint64_t now)
{
    struct wait_record *r = wait_of_locked(name, false, now);
    return r != NULL && r->next_try_ms > now ? r->next_try_ms - now : 0;
}

uint64_t vault_wait_ms(const char *name)
{
    if (name == NULL)
        return 0;
    mutex_lock(&state_lock);
    uint64_t wait = wait_ms_locked(name, timer_uptime_ms());
    mutex_unlock(&state_lock);
    return wait;
}

/* The name to write in the security log for a typed `name` (audit 8,
 * K987): an account's name - root, or one with a key slot on `dev` (the
 * volume's own list of names, readable while it is locked) - or
 * "(unknown name)", as accountk writes it. What is typed as a name is
 * often a password typed into the wrong field, and the log is read by
 * root and, without encrypted homes, kept on a plain disk. */
static const char *logged_name(const char *name, struct block_device *dev)
{
    if (strcmp(name, "root") == 0 || (dev != NULL && crypt_probe_slot(dev, name) == 1))
        return name;
    return "(unknown name)";
}

/* The wait after a wrong password for `name` (`shown`: its name in the
 * log, logged_name). */
static void wrong_password(const char *name, const char *shown)
{
    mutex_lock(&state_lock);
    uint64_t now = timer_uptime_ms();
    struct wait_record *r = wait_of_locked(name, true, now);
    r->failures++;
    uint32_t over = r->failures > WAIT_FREE ? r->failures - WAIT_FREE - 1 : 0;
    uint64_t wait = r->failures <= WAIT_FREE ? 0 : 1000ull << (over < 6 ? over : 6);
    if (wait > WAIT_MAX_MS)
        wait = WAIT_MAX_MS;
    r->next_try_ms = now + wait;
    r->last_ms = now;
    uint32_t count = r->failures;
    failures++;
    mutex_unlock(&state_lock);
    security_event(SECURITY_EVENT_LOGIN_FAILED, UID_NOBODY, 0, shown,
                   "a wrong password for the encrypted homes (%u in a row)", count);
}

/* `name` was right: its record goes. */
static void right_password(const char *name)
{
    mutex_lock(&state_lock);
    uint64_t now = timer_uptime_ms();
    struct wait_record *r = wait_of_locked(name, false, now);
    bool own = false;
    for (size_t i = 0; i < WAIT_NAMES && r != NULL && !own; i++)
        own = &waits[i].r == r;
    if (own)
        memset(r, 0, sizeof *r);        /* (a shared bucket stays) */
    mutex_unlock(&state_lock);
}

int vault_before_password_check(const char *name, const char *password)
{
    if (name == NULL || password == NULL)
        return 0;
    if (!vault_scan())
        return 0;                       /* no encrypted homes here */
    mutex_lock(&state_lock);
    bool busy = setting_up;
    mutex_unlock(&state_lock);
    if (busy)
        return 0;                       /* being set up: open, nothing to open (K993) */
    mutex_lock(&work_lock);
    mutex_lock(&state_lock);
    bool closed = volume == NULL;
    mutex_unlock(&state_lock);
    struct block_device *dev = closed ? found_get() : NULL;
    mutex_lock(&state_lock);
    bool wait = dev != NULL && wait_ms_locked(name, timer_uptime_ms()) > 0;
    bool still_known = found_known;
    mutex_unlock(&state_lock);
    if (dev == NULL && closed) {
        /* The homes are closed and their disk can't be used right now. Go on
         * without them only when there really are none. A disk claimed for
         * a moment or one whose read failed stays known (found_get): refuse,
         * as a failed crypt_open did when a reference was kept (before
         * K495). Otherwise one I/O error would let the login go on to
         * accountk without the accounts inside the homes (review of K495).
         * A disk that went, or now holds something else, was forgotten: the
         * same as none at boot, unless another disk holds the homes now. */
        mutex_unlock(&work_lock);
        if (still_known || vault_scan()) {
            security_event(SECURITY_EVENT_LOGIN_DELAYED, UID_NOBODY, 0, logged_name(name, NULL),
                           "the encrypted homes can't be read right now");
            return -EAGAIN;
        }
        return 0;                       /* the disk went: no homes here now */
    }
    if (dev == NULL) {
        mutex_unlock(&work_lock);
        return 0;                       /* open already */
    }
    if (wait) {
        const char *shown = logged_name(name, dev);
        block_put(dev);
        mutex_unlock(&work_lock);
        security_event(SECURITY_EVENT_LOGIN_DELAYED, UID_NOBODY, 0, shown,
                       "the encrypted homes: tried again during the wait");
        return -EAGAIN;
    }
    struct crypt_volume *v = NULL;
    int err = crypt_open(dev, name, password, VAULT_DEVICE, &v);
    bool recovered = false;
    if (err == -EACCES && strcmp(name, "root") == 0) {
        char key[40];
        if (crypt_recovery_normalize(password, key, sizeof key)) {
            err = crypt_open(dev, CRYPT_RECOVERY, key, VAULT_DEVICE, &v);
            recovered = err == 0;
        }
        secure_zero(key, sizeof key);
    }
    if (err < 0 && err != -EACCES)
        klog_fail("Homes: can't open the encrypted homes on %s (%s)", dev->name,
                  error_name(err));
    const char *shown = err == -EACCES ? logged_name(name, dev) : name;
    block_put(dev);
    if (err == -EACCES) {
        mutex_unlock(&work_lock);
        wrong_password(name, shown);
        return -EACCES;
    }
    if (err < 0) {
        mutex_unlock(&work_lock);
        return err;
    }
    mutex_lock(&state_lock);
    volume = v;
    failures = 0;
    mutex_unlock(&state_lock);
    right_password(recovered ? "root" : name);
    klog_ok("Homes: the encrypted homes are open (by %s's %s)", name,
            recovered ? "recovery key" : "password");
    int mounted = mount_volume(v);
    mutex_unlock(&work_lock);
    /* /home onto it now (also under a session that is going on: someone
     * logged in at the console while the homes were in memory). */
    int moved = mounted < 0 ? mounted : homes_use_vault_now();
    if (moved < 0)
        klog_warn("Homes: /home stays where it is for now (%s)", error_name(moved));
    if (recovered) {
        /* Root's password is forgotten: the recovery key is root's
         * password now (and so wraps root's slot too). */
        struct cred saved = cred_begin_system_work();
        int set = account_root_recovery_key_used(password);
        cred_end_system_work(saved);
        if (set == 0) {
            mutex_lock(&state_lock);
            root_has_recovery_key = true;
            mutex_unlock(&state_lock);
        }
        security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "root",
                       "the encrypted homes were opened with the recovery key; root's "
                       "password is now that key%s", set == 0 ? "" : " (could not be set)");
        klog_warn("Homes: opened with the recovery key: root's password is now the recovery "
                  "key - choose a new one with passwd");
    }
    return 0;
}

/* --------------------------------------------------------- the slots -- */

static int set_slot(const char *name, const char *password)
{
    mutex_lock(&work_lock);
    struct crypt_volume *v = volume;
    int err = v == NULL ? 0 : crypt_slot_set(v, name, password, iterations());
    mutex_unlock(&work_lock);
    return err;
}

/*
 * Is `password` (root's, just found right) the recovery key? Only one
 * shaped like a recovery key is checked against the recovery slot (one
 * PBKDF2), so an ordinary password costs nothing.
 */
static void note_root_password(const char *password)
{
    char key[40];
    bool shaped = crypt_recovery_normalize(password, key, sizeof key);
    mutex_lock(&state_lock);
    bool known = root_has_recovery_key;
    mutex_unlock(&state_lock);
    bool is_key = false;
    if (shaped && known) {
        is_key = true;                  /* (passwd resets it; a recovery login sets it) */
    } else if (shaped) {
        mutex_lock(&work_lock);
        struct crypt_volume *v = volume;
        is_key = v != NULL && crypt_check(crypt_under(v), CRYPT_RECOVERY, key) == 0;
        mutex_unlock(&work_lock);
    }
    secure_zero(key, sizeof key);
    mutex_lock(&state_lock);
    root_has_recovery_key = is_key;
    mutex_unlock(&state_lock);
}

int vault_recovery_key_check(const char *password)
{
    if (password == NULL)
        return -EINVAL;
    mutex_lock(&state_lock);
    bool wait = wait_ms_locked("root", timer_uptime_ms()) > 0;
    mutex_unlock(&state_lock);
    if (wait)
        return -EAGAIN;
    char key[40];
    bool shaped = crypt_recovery_normalize(password, key, sizeof key);
    int err = -EACCES;
    mutex_lock(&work_lock);
    struct crypt_volume *v = volume;
    if (v == NULL)
        err = -ENOENT;
    else if (shaped)
        err = crypt_check(crypt_under(v), CRYPT_RECOVERY, key) == 0 ? 0 : -EACCES;
    mutex_unlock(&work_lock);
    secure_zero(key, sizeof key);
    if (err == -EACCES)
        wrong_password("root", "root");
    else if (err == 0)
        right_password("root");
    return err;
}

bool vault_root_password_is_recovery_key(void)
{
    mutex_lock(&state_lock);
    bool is_key = root_has_recovery_key;
    mutex_unlock(&state_lock);
    return is_key;
}

void vault_password_known(const char *name, const char *password)
{
    if (!vault_is_open() || !is_person(name))
        return;
    mutex_lock(&state_lock);
    bool busy = setting_up;
    mutex_unlock(&state_lock);
    if (busy)
        return;                         /* (K993: the next right password gives it) */
    if (strcmp(name, "root") == 0)
        note_root_password(password);
    mutex_lock(&work_lock);
    bool has = volume == NULL || crypt_slot_has(volume, name);
    mutex_unlock(&work_lock);
    if (has)
        return;
    int err = set_slot(name, password);
    if (err == 0)
        klog_info("Homes: %s's password opens the encrypted homes from now on", name);
    else
        klog_warn("Homes: can't give %s a key to the encrypted homes (%s)", name,
                  error_name(err));
}

int vault_password_changed(const char *name, const char *password)
{
    if (strcmp(name, "root") == 0) {
        mutex_lock(&state_lock);
        root_has_recovery_key = false;  /* a new one (vault_password_known looks again) */
        mutex_unlock(&state_lock);
    }
    if (!vault_is_open() || strcmp(name, CRYPT_RECOVERY) == 0)
        return 0;
    int err = set_slot(name, password);
    if (err < 0)
        klog_fail("Homes: %s's new password does not open the encrypted homes (%s); the old "
                  "one still does", name, error_name(err));
    return err;
}

void vault_account_deleted(const char *name)
{
    if (!vault_is_open())
        return;
    mutex_lock(&work_lock);
    int err = volume == NULL ? 0 : crypt_slot_remove(volume, name);
    mutex_unlock(&work_lock);
    if (err < 0 && err != -ENOENT)
        klog_warn("Homes: %s's key to the encrypted homes stays (%s)", name, error_name(err));
}

bool vault_locked_without_key(const char *name)
{
    mutex_lock(&state_lock);
    bool closed = volume == NULL;
    mutex_unlock(&state_lock);
    struct block_device *dev = closed ? found_get() : NULL;
    if (dev == NULL)
        return false;
    bool none = crypt_probe_slot(dev, name) == 0;
    block_put(dev);
    return none;
}

bool vault_has_slot(const char *name)
{
    mutex_lock(&work_lock);
    bool has = volume != NULL && crypt_slot_has(volume, name);
    mutex_unlock(&work_lock);
    return has;
}

int vault_new_recovery_key(char *recovery_out)
{
    char key[40];
    int made = crypt_recovery_make(recovery_out);
    if (made < 0)
        return made;
    crypt_recovery_normalize(recovery_out, key, sizeof key);
    mutex_lock(&work_lock);
    int err = volume == NULL ? -ENOENT : crypt_slot_set(volume, CRYPT_RECOVERY, key, iterations());
    mutex_unlock(&work_lock);
    secure_zero(key, sizeof key);
    if (err < 0)
        secure_zero(recovery_out, CRYPT_RECOVERY_TEXT);
    else
        security_event(SECURITY_EVENT_PASSWORD_CHANGED, UID_ROOT, 0, "recovery",
                       "a new recovery key for the encrypted homes");
    return err;
}

void vault_get_status(struct vault_status *out)
{
    memset(out, 0, sizeof *out);
    mutex_lock(&work_lock);
    mutex_lock(&state_lock);
    out->present = found_known || volume != NULL;
    out->open = volume != NULL;
    out->failures = failures;
    if (found_known)
        strlcpy(out->device, found_name, sizeof out->device);
    struct crypt_volume *v = volume;
    mutex_unlock(&state_lock);
    if (v != NULL) {
        struct crypt_info info;
        crypt_get_info(v, &info);
        strlcpy(out->device, info.under, sizeof out->device);
        out->ready = info.ready;
        out->data_bytes = info.data_bytes;
        out->slots_used = info.slots_used;
        out->recovery = info.recovery;
        out->hardware = info.hardware;
        out->iterations = info.iterations;
    } else {
        out->ready = out->present;
    }
    mutex_unlock(&work_lock);
}

/* --------------------------------------------- the old FAT32 disk -- */

/* tree_delete's look at each file before it goes (fs/tree.h): its bytes
 * overwritten with zeros and synced. As root. */
static int shred_file(struct vfs_file *f, const struct file_info *info, void *arg)
{
    const uint8_t *zeros = arg;
    int err = 0;
    for (uint64_t at = 0; at < info->size && err == 0;) {
        size_t n = info->size - at < COPY_CHUNK ? (size_t)(info->size - at) : COPY_CHUNK;
        long w = vfs_write(f, zeros, n);
        err = w < 0 ? (int)w : (size_t)w == n ? 0 : -EIO;
        at += n;
    }
    return err == 0 ? vfs_file_sync(f) : err;
}

/* `path` and everything in it overwritten and deleted (never following a
 * link: a link is deleted itself). Nothing there: 0. */
static int shred_tree(const char *path, uint8_t *zeros)
{
    struct tree_delete how = { TREE_DEPTH_MAX, shred_file, zeros, false };
    int err = tree_delete(path, &how);
    return err == -ENOENT ? 0 : err;
}

static const char *const moved_folders[] = { "Home", "System", "Logs" };

/* The FAT32 disk at `mount`'s old Kovalen folders: wiped. As root. */
static void wipe_old_folders(const char *mount)
{
    uint8_t *zeros = kzalloc(COPY_CHUNK);
    if (zeros == NULL)
        return;
    for (size_t i = 0; i < sizeof moved_folders / sizeof moved_folders[0]; i++) {
        char path[FILE_PATH_MAX];
        struct file_info info;
        if (path_join(path, sizeof path, "%s/Kovalen/%s", mount, moved_folders[i]) < 0 ||
            vfs_stat(path, &info) < 0)
            continue;
        int err = shred_tree(path, zeros);
        if (err == 0)
            klog_info("Homes: %s was overwritten and deleted (it is in the encrypted homes)",
                      path);
        else
            klog_warn("Homes: %s could not be wiped completely (%s): delete it by hand",
                      path, error_name(err));
    }
    vfs_sync_path(mount);
    kfree(zeros);
}

/* The note on a FAT32 disk: which volume its homes went to. 1 (and the
 * id), 0: no note, -1: a note that doesn't say (cut while written),
 * -2: a note that is there but can't be read (a read error, a folder in
 * its place: K1186 - never taken for "no note"). */
static int read_note(const char *mount, uint8_t id[16])
{
    char path[FILE_PATH_MAX];
    void *data = NULL;
    size_t size = 0;
    int err = path_join(path, sizeof path, "%s/" VAULT_FAT_NOTE, mount);
    if (err < 0)
        return -1;                      /* (a mount path that long: unreadable) */
    err = vfs_read_whole(path, 1024, &data, &size);
    if (err < 0)
        return err == -ENOENT ? 0 : -2;
    const char *text = data;
    const char *at = NULL;
    for (size_t i = 0; i + 7 + 32 <= size && at == NULL; i++)   /* "volume ID" on a line */
        if ((i == 0 || text[i - 1] == '\n') && memcmp(text + i, "volume ", 7) == 0)
            at = text + i + 7;
    bool ok = at != NULL;
    for (int i = 0; ok && i < 16; i++) {
        uint8_t byte = 0;
        for (int j = 0; j < 2 && ok; j++) {
            char c = at[2 * i + j];
            int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            ok = v >= 0;
            byte = (uint8_t)(byte << 4 | (v & 15));
        }
        id[i] = byte;
    }
    kfree(data);
    return ok ? 1 : -1;
}

static int write_note(const char *mount, const uint8_t id[16])
{
    char path[FILE_PATH_MAX], text[400], hex[33];
    int made = path_join(path, sizeof path, "%s/" VAULT_FAT_NOTE, mount);
    if (made < 0)
        return made;
    id_text(id, hex);
    int n = ksnprintf(text, sizeof text,
                      "Kovalen keeps the homes, the accounts and the settings that were\n"
                      "here in an encrypted volume now (`homes` in Kovalen's shell):\n"
                      "volume %s\n"
                      "Without it, this disk is not used for homes.\n", hex);
    struct vfs_file *f;
    int err = vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f);
    if (err < 0)
        return err;
    long w = vfs_write(f, text, (size_t)n);
    vfs_close(f);
    err = w < 0 ? (int)w : w != n ? -EIO : 0;
    return err == 0 ? vfs_sync_path(path) : err;
}

/* Are the FAT32 disk at `mount`'s old Kovalen folders (moved_folders)
 * still there - any of them, or one that can't be looked at? */
static bool old_folders_here(const char *mount)
{
    char path[FILE_PATH_MAX];
    struct cred saved = cred_begin_system_work();
    bool here = false;
    for (size_t i = 0; !here && i < sizeof moved_folders / sizeof moved_folders[0]; i++) {
        struct file_info info;
        if (path_join(path, sizeof path, "%s/Kovalen/%s", mount, moved_folders[i]) < 0)
            continue;
        int err = vfs_stat(path, &info);
        here = err != -ENOENT;
    }
    cred_end_system_work(saved);
    return here;
}

bool vault_noted_on(const char *mount)
{
    uint8_t id[16];
    struct cred saved = cred_begin_system_work();
    int noted = read_note(mount, id);
    cred_end_system_work(saved);
    return noted != 0;
}

bool vault_noted_missing(void)
{
    if (vault_present())
        return false;
    char path[FILE_PATH_MAX];
    struct filesystem *fs;
    for (size_t i = 0; vfs_mount_at_index(i, path, &fs); i++) {
        bool disk_path = strncmp(path, "/disk", 5) == 0 && strchr(path + 1, '/') == NULL;
        /* Only the system disk's note counts: a stick carrying one is not
         * this computer's (K1410 review L1). */
        if (disk_path && strcmp(fs->type, "fat32") == 0 && fs->device != NULL &&
            storage_system_disk_allowed(fs->device, NULL) && vault_noted_on(path))
            return true;
    }
    return false;
}

bool vault_known(void)
{
    return vault_present() || vault_noted_missing();
}

bool vault_fat_usable(const char *mount)
{
    uint8_t id[16];
    struct cred saved = cred_begin_system_work();
    int noted = read_note(mount, id);
    cred_end_system_work(saved);
    if (noted == 0)
        return !vault_scan();           /* encrypted homes elsewhere: not this */
    mutex_lock(&state_lock);
    bool ours = noted > 0 && (found_known || volume != NULL) && memcmp(found_id, id, 16) == 0;
    mutex_unlock(&state_lock);
    if (ours || vault_scan())
        return false;
    /* FAIL CLOSED (K1186): a note that can't be read says nothing about
     * where the homes are - never "no note", never deleted. */
    if (noted == -2) {
        klog_warn("Homes: %s/" VAULT_FAT_NOTE " can't be read: its homes may be in an "
                  "encrypted volume, so homes are in memory until it can", mount);
        return false;
    }
    /* A setup that never finished (its volume isn't ready): this disk's
     * homes are all still here. The note goes; it is used as before. A
     * note cut while it was written is one of those: it is written (and
     * synced) before the volume is made ready - and the old folders are
     * still all here then (they go only after the volume is ready). A note
     * that doesn't say on a disk whose old folders are gone is a finished
     * move whose volume isn't here (K1186): not used, kept. */
    bool unfinished = noted == -1 && old_folders_here(mount);
    if (noted == -1 && !unfinished) {
        klog_warn("Homes: %s/" VAULT_FAT_NOTE " is damaged and the homes moved off %s: "
                  "homes are in memory until their encrypted volume is here", mount, mount);
        return false;
    }
    if (!unfinished)
        scan_devices(NULL, NULL, id, &unfinished);
    if (!unfinished) {
        klog_warn("Homes: %s's homes are in an encrypted volume that isn't here: homes are in "
                  "memory until it is", mount);
        return false;
    }
    char path[FILE_PATH_MAX];
    if (path_join(path, sizeof path, "%s/" VAULT_FAT_NOTE, mount) < 0)
        return false;
    saved = cred_begin_system_work();
    vfs_unlink(path);
    vfs_sync_path(mount);
    cred_end_system_work(saved);
    klog_warn("Homes: moving the homes from %s into an encrypted volume was interrupted; "
              "they stay on %s (run `homes setup` again)", mount, mount);
    return true;
}

/* /home is on the volume now: the FAT32 disks that held the homes before
 * lose their old folders (also when a setup was cut before it got so
 * far). */
static void finish_move(void)
{
    uint8_t id[16];
    mutex_lock(&state_lock);
    memcpy(id, found_id, 16);
    mutex_unlock(&state_lock);
    char path[FILE_PATH_MAX];
    struct filesystem *fs;
    for (size_t i = 0; vfs_mount_at_index(i, path, &fs); i++) {
        uint8_t noted[16];
        if (strcmp(fs->type, "fat32") != 0 || fs->read_only || read_note(path, noted) != 1 ||
            memcmp(noted, id, 16) != 0)
            continue;
        char old[FILE_PATH_MAX];
        bool left = false;
        for (size_t j = 0; j < sizeof moved_folders / sizeof moved_folders[0]; j++) {
            struct file_info info;
            left |= path_join(old, sizeof old, "%s/Kovalen/%s", path, moved_folders[j]) == 0 &&
                    vfs_stat(old, &info) == 0;
        }
        if (left)
            wipe_old_folders(path);
    }
}

void vault_homes_switched(void)
{
    struct cred saved = cred_begin_system_work();
    finish_move();
    cred_end_system_work(saved);
}

/* ------------------------------------------------------------- setup -- */

struct copy_state {
    vault_progress progress;
    void          *arg;
    uint64_t       files, bytes, last_said;
    uint8_t       *buffer, *check;
};

static void say(struct copy_state *c, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
static void say(struct copy_state *c, const char *format, ...)
{
    char line[200];
    va_list args;
    va_start(args, format);
    kvsnprintf(line, sizeof line, format, args);
    va_end(args);
    klog_info("Homes setup: %s", line);
    if (c->progress != NULL)
        c->progress(line, c->arg);
}

/* Copy one file, then read the copy back and compare: a copy only counts
 * when it is checked. */
static int copy_file(struct copy_state *c, const char *from, const char *to, uint64_t size)
{
    struct vfs_file *in, *out;
    int err = vfs_open(from, FILE_READ, &in);
    if (err < 0)
        return err;
    err = vfs_open(to, FILE_READ | FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &out);
    if (err < 0) {
        vfs_close(in);
        return err;
    }
    struct sha256 a, b;
    sha256_init(&a);
    uint64_t at = 0;
    while (err == 0 && at < size) {
        size_t want = size - at < COPY_CHUNK ? (size_t)(size - at) : COPY_CHUNK;
        long n = vfs_pread(in, at, c->buffer, want);
        if (n <= 0) {
            err = n < 0 ? (int)n : -EIO;
            break;
        }
        sha256_update(&a, c->buffer, (size_t)n);
        long w = vfs_write(out, c->buffer, (size_t)n);
        err = w < 0 ? (int)w : w != n ? -ENOSPC : 0;
        at += (uint64_t)n;
    }
    vfs_close(in);
    sha256_init(&b);
    for (uint64_t back = 0; err == 0 && back < at;) {
        size_t want = at - back < COPY_CHUNK ? (size_t)(at - back) : COPY_CHUNK;
        long n = vfs_pread(out, back, c->buffer, want);
        if (n <= 0) {
            err = n < 0 ? (int)n : -EIO;
            break;
        }
        sha256_update(&b, c->buffer, (size_t)n);
        back += (uint64_t)n;
    }
    vfs_close(out);
    uint8_t da[32], db[32];
    sha256_final(&a, da);
    sha256_final(&b, db);
    if (err == 0 && memcmp(da, db, 32) != 0)
        err = -EIO;
    c->files++;
    c->bytes += at;
    if (c->bytes - c->last_said >= 16u * 1024 * 1024) {
        c->last_said = c->bytes;
        say(c, "  %lu files, %lu MiB so far", c->files, c->bytes >> 20);
    }
    return err;
}

/* Copy the tree at `from` to `to` (made), with owners and modes. */
static int copy_tree(struct copy_state *c, const char *from, const char *to, int depth)
{
    if (depth > MAX_DEPTH)
        return -ENAMETOOLONG;
    struct file_info info;
    int err = vfs_lstat(from, &info);
    if (err < 0)
        return err;
    if (info.type == FILE_TYPE_LINK) {
        char *target = kmalloc(FILE_PATH_MAX);
        err = target == NULL ? -ENOMEM : vfs_readlink(from, target);
        if (err >= 0)
            err = vfs_symlink(target, to);
        kfree(target);
        if (err >= 0)
            vfs_chown(to, info.uid, info.gid);
        return err < 0 ? err : 0;
    }
    if (info.type != FILE_TYPE_DIR) {
        err = copy_file(c, from, to, info.size);
    } else {
        err = vfs_mkdir(to);
        if (err == -EEXIST)
            err = 0;
        struct vfs_file *dir = NULL;
        if (err == 0)
            err = vfs_open(from, FILE_READ | FILE_DIRECTORY, &dir);
        struct file_entry *entry = kmalloc(sizeof *entry);
        char *a = kmalloc(FILE_PATH_MAX), *b = kmalloc(FILE_PATH_MAX);
        if (entry == NULL || a == NULL || b == NULL)
            err = err == 0 ? -ENOMEM : err;
        int r = 0;
        while (err == 0 && (r = vfs_readdir(dir, entry)) == 1) {
            if (strcmp(entry->name, ".") == 0 || strcmp(entry->name, "..") == 0)
                continue;
            if (path_join(a, FILE_PATH_MAX, "%s/%s", from, entry->name) < 0 ||
                path_join(b, FILE_PATH_MAX, "%s/%s", to, entry->name) < 0)
                err = -ENAMETOOLONG;
            else
                err = copy_tree(c, a, b, depth + 1);
            if (err < 0)
                say(c, "  can't copy %s (%s)", a, error_name(err));
        }
        if (err == 0 && r < 0)
            err = r;
        if (dir != NULL)
            vfs_close(dir);
        kfree(entry);
        kfree(a);
        kfree(b);
    }
    if (err == 0) {
        vfs_chown(to, info.uid, info.gid);
        vfs_chmod(to, info.mode & 07777);
    }
    return err;
}

/* How much is in a tree (bytes; folders count 4 KiB). */
static uint64_t tree_size(const char *path, int depth)
{
    struct file_info info;
    if (depth > MAX_DEPTH || vfs_lstat(path, &info) < 0)
        return 0;
    if (info.type != FILE_TYPE_DIR)
        return info.size + 4096;
    uint64_t total = 4096;
    struct vfs_file *dir;
    if (vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return total;
    struct file_entry *entry = kmalloc(sizeof *entry);
    char *child = kmalloc(FILE_PATH_MAX);
    while (entry != NULL && child != NULL && vfs_readdir(dir, entry) == 1) {
        if (path_join(child, FILE_PATH_MAX, "%s/%s", path, entry->name) == 0)
            total += tree_size(child, depth + 1);
    }
    vfs_close(dir);
    kfree(entry);
    kfree(child);
    return total;
}

static int own(const char *path, uint32_t uid, uint32_t mode)
{
    int err = vfs_chown(path, uid, uid);
    return err == 0 ? vfs_chmod(path, mode) : err;
}

/* The checks of `homes setup` on `dev` (a reference held). */
static int usable(struct block_device *dev, bool allow_whole)
{
    struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
    if (disk->bus == BLOCK_BUS_NVME)
        return -EPERM;                  /* the laptop's own SSD: never */
    if (dev->parent == NULL && !allow_whole)
        return -EINVAL;                 /* a partition, please */
    if (dev->parent != NULL && dev->start < disk->boot_end)
        return -EPERM;                  /* the boot stick's boot partitions */
    if (!block_writable(dev))           /* read-only, but for the stick's own space */
        return -EROFS;
    if (block_in_use(dev) || block_claimed(dev))
        return -EBUSY;
    if (dev->sectors < CRYPT_MIN_SECTORS)
        return -ENOSPC;
    return 0;
}

/* `fat`: the mount of the FAT32 system disk the homes are on, or "" for
 * /home in memory. */
static int setup_now(const char *device, const char *root_password, bool allow_whole,
                     uint32_t rounds, const char *fat, char *recovery_out,
                     vault_progress progress, void *arg)
{
    struct copy_state c = { .progress = progress, .arg = arg };
    if (vault_scan())
        return -EEXIST;
    if (account_check_password("root", root_password, NULL) != 0)
        return -EACCES;
    if (rounds == 0)
        rounds = iterations();
    struct block_device *dev = block_get(device);
    if (dev == NULL)
        return -ENODEV;
    mutex_lock(&work_lock);
    int err = usable(dev, allow_whole);
    char from[FILE_PATH_MAX];
    bool on_fat = fat[0] != '\0';
    struct cred saved = cred_begin_system_work();
    uint64_t needed = 0;
    if (on_fat) {
        for (size_t i = 0; i < sizeof moved_folders / sizeof moved_folders[0]; i++) {
            if (path_join(from, sizeof from, "%s/Kovalen/%s", fat, moved_folders[i]) == 0)
                needed += tree_size(from, 0);
        }
    } else {
        needed = tree_size(HOME_PATH, 0);
    }
    /* Room for it all, the journal and some to spare. */
    if (err == 0 && needed + (needed >> 3) + (8u << 20) > (dev->sectors - CRYPT_DATA_OFFSET) *
                                                                (uint64_t)SECTOR_SIZE)
        err = -ENOSPC;

    struct crypt_volume *v = NULL;
    c.buffer = kmalloc(COPY_CHUNK);
    if (err == 0 && c.buffer == NULL)
        err = -ENOMEM;
    if (err == 0) {
        say(&c, "Making the encrypted volume on %s (%lu MiB)...", dev->name,
            (dev->sectors * SECTOR_SIZE) >> 20);
        err = crypt_create(dev, "root", root_password, rounds, VAULT_DEVICE, &v);
    }
    if (err == 0) {
        mutex_lock(&state_lock);
        volume = v;                     /* (not READY: homes.c leaves it alone) */
        setting_up = true;
        mutex_unlock(&state_lock);
        say(&c, "Making ext4 inside it...");
        err = ext4_format(crypt_device(v), "Kovalen");
    }
    if (err == 0)
        err = storage_mount(crypt_device(v), VAULT_PATH, NULL);
    if (err == 0) {
        static const struct { const char *path; uint32_t uid, mode; } dirs[] = {
            { VAULT_PATH, UID_ROOT, 0711 },
            { VAULT_PATH "/Kovalen", UID_ROOT, 0711 },
            { VAULT_PATH "/" HOMES_DISK_FOLDER, UID_ROOT, 0755 },
            { VAULT_PATH "/" SYSTEM_DISK_FOLDER, SECURITY_SERVICE_UID, 0700 },
            { VAULT_PATH "/Kovalen/Logs", UID_ROOT, 0700 },
        };
        for (size_t i = 0; err == 0 && i < sizeof dirs / sizeof dirs[0]; i++) {
            err = vfs_mkdir(dirs[i].path);
            if (err == -EEXIST)
                err = 0;
            if (err == 0)
                err = own(dirs[i].path, dirs[i].uid, dirs[i].mode);
        }
    }
    if (err == 0) {
        say(&c, "Copying %lu MiB: the homes, the accounts and the logs (each file is "
                "checked)...", needed >> 20);
        if (on_fat) {
            for (size_t i = 0; err == 0 && i < sizeof moved_folders / sizeof moved_folders[0];
                 i++) {
                char to[FILE_PATH_MAX];
                struct file_info info;
                err = path_join(from, sizeof from, "%s/Kovalen/%s", fat, moved_folders[i]);
                if (err == 0)
                    err = path_join(to, sizeof to, VAULT_PATH "/Kovalen/%s", moved_folders[i]);
                if (err == 0 && vfs_stat(from, &info) == 0)
                    err = copy_tree(&c, from, to, 0);
            }
        } else {
            err = copy_tree(&c, HOME_PATH, VAULT_PATH "/" HOMES_DISK_FOLDER, 0);
            if (err == 0)
                err = own(VAULT_PATH "/" HOMES_DISK_FOLDER, UID_ROOT, 0755);
        }
    }
    if (err == 0)
        say(&c, "Copied and checked: %lu files, %lu KiB.", c.files, c.bytes >> 10);
    /* /home in memory: the accounts go onto the volume now, not with /home
     * (which may have to wait for the next login): K822, homes.h. */
    if (err == 0 && !on_fat) {
        say(&c, "Writing the accounts onto it...");
        err = homes_keep_accounts_on_vault();
    }
    if (err == 0) {
        char key[40];
        err = crypt_recovery_make(recovery_out);
        if (err == 0) {
            crypt_recovery_normalize(recovery_out, key, sizeof key);
            err = crypt_slot_set(v, CRYPT_RECOVERY, key, rounds);
        }
        secure_zero(key, sizeof key);
    }
    if (err == 0)
        err = vfs_sync_path(VAULT_PATH);
    struct crypt_info info;
    if (v != NULL)
        crypt_get_info(v, &info);
    /* The note first, then READY (see vault_fat_usable): a cut between
     * the two leaves the FAT32 disk's homes in use, as before. */
    if (err == 0 && on_fat)
        err = write_note(fat, info.volume_id);
    if (err == 0)
        err = crypt_set_ready(v);
    cred_end_system_work(saved);

    if (err < 0) {
        /* Undone: the volume closed, the partition left as it is (its
         * header not ready, so it is not used). */
        say(&c, "Stopped: %s. Nothing changed for the homes.", error_name(err));
        if (!on_fat)
            homes_accounts_off_vault();     /* (before /vault goes) */
        if (v != NULL) {
            saved = cred_begin_system_work();
            storage_unmount(VAULT_PATH);
            cred_end_system_work(saved);
            mutex_lock(&state_lock);
            volume = NULL;
            setting_up = false;
            mutex_unlock(&state_lock);
            /* Writes its disk refused stay in the volume (crypt_close
             * -EIO: block.h, WHEN WRITES FAIL); here they are a setup that
             * is being undone, worth nothing - dropped, then closed, so
             * no volume is left open with nobody holding it. */
            if (crypt_close(v) == -EIO &&
                block_discard_failed(crypt_device(v)) >= 0)
                crypt_close(v);
        }
        if (on_fat) {
            char note[FILE_PATH_MAX];
            saved = cred_begin_system_work();
            if (path_join(note, sizeof note, "%s/" VAULT_FAT_NOTE, fat) == 0)
                vfs_unlink(note);
            cred_end_system_work(saved);
        }
        kfree(c.buffer);
        mutex_unlock(&work_lock);
        block_put(dev);
        secure_zero(recovery_out, CRYPT_RECOVERY_TEXT);
        return err;
    }
    mutex_lock(&state_lock);
    remember_found_locked(dev, info.volume_id);     /* by name: no reference (K495) */
    setting_up = false;
    mutex_unlock(&state_lock);
    kfree(c.buffer);
    mutex_unlock(&work_lock);
    block_put(dev);

    say(&c, "Switching /home and /config to it...");
    err = homes_use_vault_now();
    if (err < 0) {
        say(&c, "The homes move into it at the next login (%s now).", error_name(err));
        return 0;
    }
    say(&c, "Done. The homes, the accounts and the settings are encrypted on %s.", device);
    return 0;
}

/* setup_now, and what came of it in the security log (audit 13: a disk
 * taken over for the encrypted homes left no record of who did it). */
static int setup(const char *device, const char *root_password, bool allow_whole,
                 uint32_t rounds, const char *fat, char *recovery_out, vault_progress progress,
                 void *arg)
{
    int err = setup_now(device, root_password, allow_whole, rounds, fat, recovery_out,
                        progress, arg);
    struct cred me = cred_current();
    struct process *p = process_current();
    security_event(SECURITY_EVENT_ADMIN, me.uid, p != NULL ? process_pid(p) : 0, device,
                   "encrypted homes set up on %.31s: %s", device,
                   err == 0 ? "done" : error_name(err));
    return err;
}

int vault_setup(const char *device, const char *root_password, bool allow_whole,
                uint32_t rounds, char *recovery_out, vault_progress progress, void *arg)
{
    /* Where the homes are now: a FAT32 system disk, or memory. */
    char where[FILE_PATH_MAX], fat[FILE_PATH_MAX];
    fat[0] = '\0';
    if (homes_where(where, sizeof where)) {
        strlcpy(fat, where, sizeof fat);
        char *cut = strstr(fat, "/" HOMES_DISK_FOLDER);
        if (cut != NULL)
            *cut = '\0';
    }
    return setup(device, root_password, allow_whole, rounds, fat, recovery_out, progress, arg);
}

int vault_test_setup(const char *device, const char *root_password, const char *fat,
                     char *recovery_out, vault_progress progress, void *arg)
{
    return setup(device, root_password, true, CRYPT_MIN_ITERATIONS, fat != NULL ? fat : "",
                 recovery_out, progress, arg);
}

/* ------------------------------------------------------------ the end -- */

void vault_shutdown(void)
{
    crypt_wipe_all();
}

/*
 * Unmount /vault: synced first; tried for a moment if something has a
 * file open there only briefly (the security service appending a line).
 */
static int unmount_volume(void)
{
    struct cred saved = cred_begin_system_work();
    vfs_sync_path(VAULT_PATH);
    int err = -EBUSY;
    for (int tries = 0; tries < 50 && err == -EBUSY; tries++) {
        if (tries > 0)
            thread_sleep_ms(20);
        err = storage_unmount(VAULT_PATH);
    }
    if (err == -EINVAL)
        err = 0;                        /* (wasn't mounted) */
    cred_end_system_work(saved);
    return err;
}

int vault_lock(bool forget)
{
    mutex_lock(&work_lock);
    mutex_lock(&state_lock);
    struct crypt_volume *v = volume;
    closing = true;                     /* (homes.c doesn't choose it now) */
    mutex_unlock(&state_lock);
    int err = 0, moved = 0;
    if (v != NULL) {
        moved = homes_to_memory();
        err = moved;
        if (err == 0)
            err = unmount_volume();
        if (err == 0)
            err = crypt_close(v);       /* the key schedules wiped */
        /* Closed and the keys wiped, though the disk under it did not
         * confirm its flush (crypt_close logged it; the disk retries): the
         * homes ARE locked, so it counts as done. */
        if (err == CRYPT_CLOSED_UNFLUSHED)
            err = 0;
    }
    mutex_lock(&state_lock);
    closing = false;
    if (err == 0) {
        volume = NULL;
        if (forget) {
            forget_found_locked();
            hidden = true;              /* until vault_look_again */
        }
    }
    mutex_unlock(&state_lock);
    mutex_unlock(&work_lock);
    if (err == 0 && v != NULL) {
        klog_ok("Homes: the encrypted homes are locked: the next login opens them with a "
                "password");
    } else if (err < 0) {
        klog_warn("Homes: the encrypted homes stay open (%s)", error_name(err));
        if (moved == 0)
            homes_use_vault_now();      /* /home goes back onto it */
    }
    return err;
}

void vault_look_again(void)
{
    mutex_lock(&state_lock);
    hidden = false;
    mutex_unlock(&state_lock);
}

int vault_test_forget(void)
{
    mutex_lock(&work_lock);
    mutex_lock(&state_lock);
    struct crypt_volume *v = volume;
    hidden = true;                      /* (homes.c chooses without it now) */
    mutex_unlock(&state_lock);
    int err = 0;
    if (v != NULL) {
        homes_leave_vault();
        struct cred saved = cred_begin_system_work();
        err = storage_unmount(VAULT_PATH);
        if (err == -EINVAL)
            err = 0;                    /* (wasn't mounted) */
        cred_end_system_work(saved);
        if (err == 0)
            err = crypt_close(v);
        if (err == CRYPT_CLOSED_UNFLUSHED)
            err = 0;                    /* closed all the same (vault_lock) */
    }
    if (err == 0) {
        mutex_lock(&state_lock);
        volume = NULL;
        forget_found_locked();
        failures = 0;
        forget_all_waits_locked();
        root_has_recovery_key = false;  /* (not known after a restart) */
        mutex_unlock(&state_lock);
    }
    mutex_lock(&state_lock);
    hidden = false;
    mutex_unlock(&state_lock);
    mutex_unlock(&work_lock);
    if (err == 0)
        homes_refresh();
    return err;
}
