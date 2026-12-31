/*
 * policy.c - execution control (S3). See security.h and abi/security.h.
 *
 * WHERE PROGRAMS MAY COME FROM
 *   /bin               the boot image: read-only, put there by whoever
 *                      made the ISO. Always trusted.
 *   an allowed place   a folder or a file root allowed (`security allow`),
 *                      on the disk it was on at that moment - and the
 *                      program file there must be root's, writable by
 *                      nobody else (owner_ok; a USB stick allowed with
 *                      --removable excepted).
 * Nothing else: not /tmp, not a home folder, not a USB stick, not another
 * disk, not the system disk outside an allowed place.
 *   /InstalledApps     the installed apps (apps.c): a program there runs
 *                      only if it is an app's program and the app's every
 *                      file hashes to what the list of installed apps
 *                      says - checked on the open file below, after
 *                      writing to it is denied. An allowed place can't
 *                      take that check away.
 *
 * WHY THE CHECK IS ON THE OPEN FILE
 * exec_policy_open_image() opens the program once and asks THAT open file
 * which file system it is on - its type ("bootfs") and its disk
 * ("sata0p1", "usb0"). The bytes are then mapped from the same open file,
 * and nobody may write the file while the program runs (-ETXTBSY). Checking a
 * path and reading it again later would leave a moment in which someone
 * could unmount a trusted disk and mount their own stick at the same
 * place. The text of the path is matched against the allowed places as
 * it is: a different spelling of an allowed folder (FAT ignores case) is
 * refused, never the other way round - a spelling can only lose trust.
 *
 * SYMBOLIC LINKS: the path judged is the one the VFS really opened, with
 * every link resolved (struct vfs_file's path), never the spelling the
 * caller gave. A link inside an allowed place that points elsewhere runs
 * nothing from elsewhere; a link elsewhere pointing at an allowed program
 * runs that program, judged where it really is. An allowed place is kept
 * by its real path too (exec_policy_allow): a link in its path that is
 * changed later can't move the place.
 *
 * WHY THERE IS NO OTHER WAY IN
 * This is the only way a program's code gets into memory: process.c's
 * spawn is the only caller of elf_load_file(). A program can't make memory
 * executable itself: SYS_MEMORY_MAP and shared memory are always
 * non-executable (W^X, NX) - the KTESTs check both.
 *
 * REFUSALS are logged (a SECURITY_EVENT_EXEC_REFUSED event, a kernel log
 * warning), at most REFUSALS_LOGGED_PER_SECOND a second so a program
 * trying in a loop can't drown the log; the rest are counted.
 */
#include "security/security.h"
#include "security/apps.h"
#include "fs/vfs.h"
#include "block/block.h"
#include "proc/process.h"
#include "sched/thread.h"
#include "boot/boot_info.h"
#include "boot/verified_boot.h"    /* boot_weakening_option */
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "drivers/timer.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/klog.h"

#define REFUSALS_LOGGED_PER_SECOND 5
#define POLICY_FILE_MAX            8192

static struct spinlock policy_lock = SPINLOCK_INIT("exec policy");
static struct security_place places[SECURITY_PLACES_MAX];
static size_t   place_count;
/* The place exec_policy_allow added and is saving: not trusted until its
 * save is done (audit 8, K994). Before, programs ran from it in the
 * window, and for good if the save failed and it was taken out again.
 * SIZE_MAX: none. Under policy_lock. */
static size_t   place_unsaved = SIZE_MAX;
static void   (*allow_test_hook)(void);     /* tests: between the add and the save */
static uint32_t refused_total;
static uint64_t refusal_second;
static uint32_t refusal_count;
/* execpolicy=off (or a test): everything may run. -1: not looked yet. */
static int      open_override = -1;
/* One change (and its save) at a time. */
static struct mutex change_mutex = MUTEX_INIT(change_mutex, "exec policy change");

bool exec_policy_open(void)
{
    int open = __atomic_load_n(&open_override, __ATOMIC_ACQUIRE);
    if (open < 0) {
        open = boot_weakening_option("execpolicy=off") ? 1 : 0;
        __atomic_store_n(&open_override, open, __ATOMIC_RELEASE);
        if (open) {
            klog_warn("Security: execution control is OFF for this boot (execpolicy=off)");
            security_event(SECURITY_EVENT_RECOVERY, UID_ROOT, 0, "boot",
                           "execpolicy=off: execution control is off for this boot");
        }
    }
    return open != 0;
}

uint32_t exec_policy_refused(void)
{
    return __atomic_load_n(&refused_total, __ATOMIC_RELAXED);
}

/* Is `prefix` `path`, or a folder above it? ("/a/b" is above "/a/b/c",
 * not above "/a/bc".) */
static bool is_under(const char *path, const char *prefix)
{
    size_t n = strlen(prefix);
    if (strncmp(path, prefix, n) != 0)
        return false;
    return path[n] == '\0' || path[n] == '/' || (n > 0 && prefix[n - 1] == '/');
}

static void device_of(const struct filesystem *fs, char out[16])
{
    memset(out, 0, 16);
    if (fs->device != NULL)
        strlcpy(out, fs->device->name, 16);
}

static bool removable_device(const char *device)
{
    return strncmp(device, "usb", 3) == 0;
}

enum trust {
    TRUST_NONE,         /* refused                                       */
    TRUST_BIN,          /* the boot image                                */
    TRUST_PLACE,        /* an allowed place: the file must also be root's */
    TRUST_REMOVABLE,    /* an allowed USB stick (root accepted the risk) */
    TRUST_APP,          /* /InstalledApps: the hash rule (apps.c) decides */
};

/* The verdict for a program at `path` (normalised) on file system `fs`. */
static enum trust trusted(const char *path, const struct filesystem *fs)
{
    if (fs->type != NULL && strcmp(fs->type, "bootfs") == 0 && fs->read_only &&
        is_under(path, "/bin"))
        return TRUST_BIN;
    char device[16];
    device_of(fs, device);
    enum trust verdict = TRUST_NONE;
    uint64_t flags = spin_lock_irqsave(&policy_lock);
    for (size_t i = 0; i < place_count && verdict == TRUST_NONE; i++) {
        if (i == place_unsaved)
            continue;                   /* not saved yet (K994) */
        const struct security_place *p = &places[i];
        if (!is_under(path, p->path) || strcmp(p->device, device) != 0)
            continue;
        /* K52: the same slot is not the same disk. */
        if (p->volume != 0 && p->volume != fs->volume_serial)
            continue;
        if (!removable_device(device))
            verdict = TRUST_PLACE;
        else if (p->flags & SECURITY_ALLOW_REMOVABLE)
            verdict = TRUST_REMOVABLE;
    }
    spin_unlock_irqrestore(&policy_lock, flags);
    return verdict;
}

/*
 * In an allowed place (not a USB stick), the program file itself must be
 * root's, and nobody else may write it. An allowed folder that an
 * ordinary account can write - a FAT disk belongs to whoever is logged
 * in, /tmp is everyone's - would otherwise let that account put any
 * program there and run it: a file they make is THEIRS, so it is refused.
 * (On a USB stick everything is the logged-in person's; allowing one with
 * --removable is root accepting exactly that.)
 */
static bool owner_ok(enum trust verdict, const struct file_info *info)
{
    if (verdict != TRUST_PLACE && verdict != TRUST_APP)
        return verdict != TRUST_NONE;
    return info->uid == UID_ROOT && (info->mode & 022) == 0;
}

static void log_refusal_why(const char *path, const struct filesystem *fs, const char *why)
{
    __atomic_add_fetch(&refused_total, 1, __ATOMIC_RELAXED);
    uint64_t second = timer_uptime_ms() / 1000;
    uint64_t flags = spin_lock_irqsave(&policy_lock);
    if (second != refusal_second) {
        refusal_second = second;
        refusal_count = 0;
    }
    bool log = refusal_count++ < REFUSALS_LOGGED_PER_SECOND;
    spin_unlock_irqrestore(&policy_lock, flags);
    if (!log)
        return;
    char device[16];
    device_of(fs, device);
    struct process *me = process_current();
    struct cred who = cred_current();
    if (why != NULL) {
        security_event(SECURITY_EVENT_EXEC_REFUSED, who.uid, me != NULL ? process_pid(me) : 0,
                       me != NULL ? me->name : thread_current_name(), "%s", why);
        klog_warn("Security: %s refused: %s", path, why);
        return;
    }
    security_event(SECURITY_EVENT_EXEC_REFUSED, who.uid, me != NULL ? process_pid(me) : 0,
                   me != NULL ? me->name : thread_current_name(), "%s (%s%s%s) is not in a "
                   "trusted place", path, fs->type, device[0] ? " on " : "", device);
}

static void log_refusal(const char *path, const struct filesystem *fs)
{
    log_refusal_why(path, fs, NULL);
}

/* The verdict for an open program file: the hash rule's place first
 * (an allowed place around /InstalledApps can't skip the hash). */
static enum trust trusted_file(const struct vfs_file *file)
{
    if (apps_in_place(file))
        return TRUST_APP;
    return trusted(file->path, file->fs);
}

bool exec_policy_boot_image(const struct vfs_file *file)
{
    if (file == NULL || file->fs == NULL)
        return false;
    const char *path = file->path;      /* where it really is: links resolved */
    return strcmp(file->fs->type, "bootfs") == 0 && file->fs->read_only &&
           strncmp(path, "/bin/", 5) == 0 && path[5] != '\0' && strchr(path + 5, '/') == NULL;
}

int exec_policy_open_image(const char *path, uint64_t max_size, struct vfs_file **file_out,
                           uint64_t *size_out)
{
    struct vfs_file *file;
    int err = vfs_open(path, FILE_READ, &file);
    if (err < 0)
        return err;
    /* Where the file really is, links resolved (see SYMBOLIC LINKS). */
    const char *real = file->path;
    bool open = exec_policy_open();
    enum trust verdict = open ? TRUST_BIN : trusted_file(file);
    if (verdict == TRUST_NONE) {
        log_refusal(real, file->fs);
        vfs_close(file);
        return -EUNTRUSTED;
    }
    struct file_info info;
    err = vfs_fstat(file, &info);
    if (err == 0 && !owner_ok(verdict, &info)) {
        log_refusal(real, file->fs);
        vfs_close(file);
        return -EUNTRUSTED;
    }
    if (err == 0 && info.type != FILE_TYPE_FILE)
        err = -EISDIR;
    if (err == 0 && info.size > max_size)
        err = -EFBIG;
    /* From here until the program ends, nobody writes the file: what was
     * checked is what runs (debt K90). The size is read again under the
     * deny - a writer that closed in between may have changed it. */
    if (err == 0)
        err = vfs_deny_write(file);
    if (err == 0) {
        err = vfs_fstat(file, &info);
        if (err == 0 && info.size > max_size)
            err = -EFBIG;
        /* An installed app: its bytes are hashed through this very file,
         * writing to it denied already - what is hashed is what is mapped
         * (apps.c, THE HASH RULE). */
        if (err == 0 && verdict == TRUST_APP) {
            char why[288];
            err = apps_check_image(file, why, sizeof why);
            if (err == -EUNTRUSTED)
                log_refusal_why(real, file->fs, why);
        }
        if (err < 0)
            vfs_allow_write(file);
    }
    if (err < 0) {
        vfs_close(file);
        return err;
    }
    *file_out = file;
    *size_out = info.size;
    return 0;
}

void exec_policy_close_image(struct vfs_file *file)
{
    vfs_allow_write(file);
    vfs_close(file);
}

int exec_policy_check(const char *path)
{
    char normal[FILE_PATH_MAX];
    int err = vfs_normalize(path, normal);
    if (err < 0)
        return err;
    struct vfs_file *file;
    err = vfs_open(normal, FILE_READ, &file);
    if (err < 0)
        return err;
    if (!exec_policy_open()) {
        enum trust verdict = trusted_file(file);
        struct file_info info;
        if (verdict == TRUST_NONE)
            err = -EUNTRUSTED;
        else if ((err = vfs_fstat(file, &info)) == 0 && !owner_ok(verdict, &info))
            err = -EUNTRUSTED;
        else if (err == 0 && verdict == TRUST_APP)
            err = apps_check_image(file, NULL, 0);
    }
    vfs_close(file);
    return err;
}

/* ------------------------------------------------- the policy file -- */

/*
 * The file, in the security store:
 *   # comments
 *   allow<TAB>DEVICE<TAB>FLAGS<TAB>PATH       (DEVICE "-" for memory)
 *   # end of the execution policy             the last line (K500)
 * The path is last, so it may hold spaces. A damaged file is ignored as
 * a whole: no place is trusted then but /bin - which can't lock anyone
 * out, because everything Kovalen needs is in /bin.
 *
 * THE END LINE (K500) is a comment, so older builds read a newer file,
 * and a file without it (saved before K500) still reads. It decides only
 * a lone `exec-policy.new` - a first save cut before its rename, read in
 * the file's place (security_store_settle): a prefix cut between two
 * lines, or inside a path ("/disk/apps/x" cut to "/disk/a", ANOTHER
 * folder), can parse, but never ends with the end line, so it is kept
 * aside and never trusted.
 */
#define POLICY_END_LINE "# end of the execution policy\n"
/* Every place at its longest ("allow", a 15-byte device, "@" and 8 hex
 * digits, 10 digits of flags, a path, 4 separators) with the two comment
 * lines and the end line fits the file: a full policy always saves. */
_Static_assert(256 + SECURITY_PLACES_MAX * (5 + 15 + 9 + 10 + FILE_PATH_MAX + 4) +
               sizeof POLICY_END_LINE <= POLICY_FILE_MAX, "a full policy must fit its file");

/* The file's text into out[size]: its length, or 0 if it doesn't fit
 * (never a cut file: the save refuses it, -EFBIG). */
static size_t format_policy(char *out, size_t size)
{
    size_t at = ksnprintf(out, size, "# Kovalen execution control: the places programs may "
                          "run from besides /bin.\n# Written by the security service; "
                          "change it with 'security allow' / 'security disallow'.\n");
    uint64_t flags = spin_lock_irqsave(&policy_lock);
    for (size_t i = 0; i < place_count && at < size; i++) {
        const char *device = places[i].device[0] ? places[i].device : "-";
        if (places[i].volume != 0)      /* the device with its volume: usb0@1A2B3C4D */
            at += ksnprintf(out + at, size - at, "allow\t%s@%08x\t%u\t%s\n", device,
                            places[i].volume, places[i].flags, places[i].path);
        else
            at += ksnprintf(out + at, size - at, "allow\t%s\t%u\t%s\n", device,
                            places[i].flags, places[i].path);
    }
    spin_unlock_irqrestore(&policy_lock, flags);
    if (at < size)
        at += ksnprintf(out + at, size - at, "%s", POLICY_END_LINE);
    return at < size ? at : 0;
}

/* Does `text` end with the end line, as a line of its own (K500)? */
static bool policy_complete(const char *text, size_t size)
{
    size_t n = sizeof POLICY_END_LINE - 1;
    return size >= n && memcmp(text + size - n, POLICY_END_LINE, n) == 0 &&
           (size == n || text[size - n - 1] == '\n');
}

static int parse_policy(const char *text, size_t size, struct security_place *out,
                        size_t *count_out)
{
    size_t count = 0, i = 0;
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
        char copy[FILE_PATH_MAX + 64];
        if (length >= sizeof copy || count == SECURITY_PLACES_MAX)
            return -EINVAL;
        memcpy(copy, line, length);
        copy[length] = '\0';
        char *field[4];
        char *p = copy;
        for (int f = 0; f < 4; f++) {
            field[f] = p;
            if (f < 3) {
                p = strchr(p, '\t');
                if (p == NULL)
                    return -EINVAL;
                *p++ = '\0';
            }
        }
        /* "usb0@1A2B3C4D": the device, then the volume's serial (K52). */
        uint32_t volume = 0;
        char *at = strchr(field[1], '@');
        if (at != NULL) {
            *at++ = '\0';
            int digits = 0;
            for (; *at; at++, digits++) {
                int v = (*at >= '0' && *at <= '9') ? *at - '0'
                      : (*at >= 'a' && *at <= 'f') ? *at - 'a' + 10
                      : (*at >= 'A' && *at <= 'F') ? *at - 'A' + 10 : -1;
                if (v < 0 || digits == 8)
                    return -EINVAL;
                volume = volume << 4 | (uint32_t)v;
            }
            if (digits == 0)
                return -EINVAL;
        }
        if (strcmp(field[0], "allow") != 0 || strlen(field[1]) >= 16 ||
            field[3][0] != '/' || strcmp(field[3], "/") == 0)
            return -EINVAL;
        uint32_t flags = 0;
        for (const char *d = field[2]; *d; d++) {
            if (*d < '0' || *d > '9' || flags > 1000)
                return -EINVAL;
            flags = flags * 10 + (uint32_t)(*d - '0');
        }
        if (flags & ~SECURITY_ALLOW_FLAGS)
            return -EINVAL;
        char normal[FILE_PATH_MAX];
        if (vfs_normalize(field[3], normal) < 0 || strcmp(normal, field[3]) != 0)
            return -EINVAL;
        struct security_place *place = &out[count++];
        memset(place, 0, sizeof *place);
        strlcpy(place->path, normal, sizeof place->path);
        if (strcmp(field[1], "-") != 0)
            strlcpy(place->device, field[1], sizeof place->device);
        place->flags = flags;
        place->volume = volume;
    }
    *count_out = count;
    return 0;
}

void exec_policy_load_store(void)
{
    /* change_mutex from the read to the settle (K500): a save (all under
     * it) can't put a newer NAME.new in place of the one judged here. */
    mutex_lock(&change_mutex);
    void *data;
    size_t size;
    int err = security_store_read(EXEC_POLICY_FILE, POLICY_FILE_MAX, &data, &size);
    if (err == -ENOENT) {
        mutex_unlock(&change_mutex);
        klog_info("Security: no execution policy saved: programs run from /bin only");
        return;
    }
    if (err < 0) {
        mutex_unlock(&change_mutex);
        klog_fail("Security: can't read the execution policy (%s): programs run from "
                  "/bin only", error_name(err));
        return;
    }
    struct security_place *parsed = kmalloc(sizeof places);
    size_t count = 0;
    err = parsed == NULL ? -ENOMEM : parse_policy(data, size, parsed, &count);
    /* Whole: it parses and ends with the end line (above). */
    bool whole = err == 0 && policy_complete(data, size);
    kfree(data);
    /* What was read may be an unfinished first save (K426): whole, it
     * becomes the file; cut short, it is kept aside and there is no
     * policy, as before that save. When `exec-policy` itself was read
     * (settle: 0) the end line doesn't matter: a file saved before K500
     * has none. (Out of memory says nothing.) */
    if (err != -ENOMEM) {
        unsigned number = 0;
        if (security_store_settle(EXEC_POLICY_FILE, whole, &number) == 1 && !whole) {
            mutex_unlock(&change_mutex);
            klog_warn("Security: an unfinished first save of the execution policy was "
                      "kept aside (%s.unfinished-%u): programs run from /bin only",
                      EXEC_POLICY_FILE, number);
            kfree(parsed);
            return;
        }
    }
    if (err == 0) {
        uint64_t flags = spin_lock_irqsave(&policy_lock);
        memcpy(places, parsed, sizeof places);
        place_count = count;
        spin_unlock_irqrestore(&policy_lock, flags);
        klog_ok("Security: execution policy read: /bin and %lu allowed place(s)",
                (uint64_t)count);
    } else {
        klog_fail("Security: the execution policy file is damaged (%s): programs run "
                  "from /bin only", error_name(err));
    }
    mutex_unlock(&change_mutex);
    kfree(parsed);
}

/* change_mutex held: save the places (if there is a store). */
static int save_locked(void)
{
    char *text = kmalloc(POLICY_FILE_MAX);
    if (text == NULL)
        return -ENOMEM;
    size_t n = format_policy(text, POLICY_FILE_MAX);
    int err = n == 0 ? -EFBIG : security_store_replace(EXEC_POLICY_FILE, text, n);
    kfree(text);
    return err == -ENOENT ? 0 : err;     /* no store: kept in memory only */
}

void exec_policy_test_allow_hook(void (*hook)(void))
{
    __atomic_store_n(&allow_test_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool exec_policy_test_allow_hook_disarm(void)
{
    return __atomic_exchange_n(&allow_test_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

int exec_policy_allow(const char *path, uint32_t flags)
{
    if (flags & ~SECURITY_ALLOW_FLAGS)
        return -EINVAL;
    char normal[FILE_PATH_MAX];
    int err = vfs_realpath(path, true, normal);     /* the place, not a link to it */
    if (err < 0)
        return err;
    if (strcmp(normal, "/") == 0)
        return -EINVAL;             /* everything: that is execpolicy=off */
    struct fs_info fs;
    struct file_info info;
    err = vfs_stat(normal, &info);
    if (err == 0)
        err = vfs_statfs(normal, &fs);
    uint32_t volume = 0;
    if (err == 0)
        err = vfs_volume_serial(normal, &volume);
    if (err < 0)
        return err;
    if (removable_device(fs.device) && !(flags & SECURITY_ALLOW_REMOVABLE))
        return -EPERM;              /* a USB stick: only when said so */
    if (!removable_device(fs.device))
        flags &= ~SECURITY_ALLOW_REMOVABLE;

    mutex_lock(&change_mutex);
    uint64_t lock_flags = spin_lock_irqsave(&policy_lock);
    err = place_count == SECURITY_PLACES_MAX ? -ENOSPC : 0;
    for (size_t i = 0; i < place_count && err == 0; i++)
        if (strcmp(places[i].path, normal) == 0 && strcmp(places[i].device, fs.device) == 0 &&
            places[i].volume == volume)
            err = -EEXIST;
    if (err == 0) {
        struct security_place *p = &places[place_count++];
        memset(p, 0, sizeof *p);
        strlcpy(p->path, normal, sizeof p->path);
        strlcpy(p->device, fs.device, sizeof p->device);
        p->flags = flags;
        p->volume = volume;
        place_unsaved = place_count - 1;
    }
    spin_unlock_irqrestore(&policy_lock, lock_flags);
    if (err == 0) {
        void (*hook)(void) = __atomic_exchange_n(&allow_test_hook, NULL, __ATOMIC_ACQ_REL);
        if (hook != NULL)
            hook();
        err = save_locked();
        lock_flags = spin_lock_irqsave(&policy_lock);
        if (err < 0)                    /* not kept: not done either */
            place_count--;
        place_unsaved = SIZE_MAX;       /* saved: trusted from now on */
        spin_unlock_irqrestore(&policy_lock, lock_flags);
    }
    mutex_unlock(&change_mutex);
    if (err == 0) {
        struct process *me = process_current();
        struct cred who = cred_current();
        security_event(SECURITY_EVENT_POLICY_CHANGED, who.uid, me ? process_pid(me) : 0,
                       me ? me->name : thread_current_name(), "allowed programs in %s (%s%s)",
                       normal, fs.device[0] ? fs.device : "memory",
                       (flags & SECURITY_ALLOW_REMOVABLE) ? ", removable" : "");
    }
    return err;
}

int exec_policy_disallow(const char *path)
{
    /* As written, or as a link in it leads (the places are kept by their
     * real paths): either removes it. */
    char normal[FILE_PATH_MAX], real[FILE_PATH_MAX];
    int err = vfs_normalize(path, normal);
    if (err < 0)
        return err;
    if (vfs_realpath(normal, true, real) < 0)
        strlcpy(real, normal, sizeof real);
    mutex_lock(&change_mutex);
    struct security_place removed;
    size_t removed_at = SECURITY_PLACES_MAX;
    uint64_t flags = spin_lock_irqsave(&policy_lock);
    for (size_t i = 0; i < place_count; i++)
        if (strcmp(places[i].path, normal) == 0 || strcmp(places[i].path, real) == 0) {
            removed = places[i];
            removed_at = i;
            memmove(&places[i], &places[i + 1], (place_count - i - 1) * sizeof places[0]);
            place_count--;
            break;
        }
    spin_unlock_irqrestore(&policy_lock, flags);
    err = removed_at == SECURITY_PLACES_MAX ? -ENOENT : save_locked();
    if (err < 0 && removed_at != SECURITY_PLACES_MAX) {
        flags = spin_lock_irqsave(&policy_lock);       /* put it back */
        memmove(&places[removed_at + 1], &places[removed_at],
                (place_count - removed_at) * sizeof places[0]);
        places[removed_at] = removed;
        place_count++;
        spin_unlock_irqrestore(&policy_lock, flags);
    }
    mutex_unlock(&change_mutex);
    if (err == 0) {
        struct process *me = process_current();
        struct cred who = cred_current();
        security_event(SECURITY_EVENT_POLICY_CHANGED, who.uid, me ? process_pid(me) : 0,
                       me ? me->name : thread_current_name(), "no programs from %s any more",
                       normal);
    }
    return err;
}

size_t exec_policy_places(struct security_place *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&policy_lock);
    size_t n = place_count;
    for (size_t i = 0; i < n && i < max; i++)
        out[i] = places[i];
    spin_unlock_irqrestore(&policy_lock, flags);
    return n;
}

void exec_policy_test_reset(void)
{
    uint64_t flags = spin_lock_irqsave(&policy_lock);
    place_count = 0;
    memset(places, 0, sizeof places);
    spin_unlock_irqrestore(&policy_lock, flags);
}

void exec_policy_test_open(bool open)
{
    __atomic_store_n(&open_override, open ? 1 : 0, __ATOMIC_RELEASE);
}

int exec_policy_test_override(int value)
{
    if (value < -1 || value > 1)
        value = -1;
    return __atomic_exchange_n(&open_override, value, __ATOMIC_ACQ_REL);
}
