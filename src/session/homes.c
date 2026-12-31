/*
 * homes.c - /home and /config. See homes.h.
 *
 * STATE (under homes_lock)
 *   ram        the RAM filesystem mounted at /home, or NULL
 *   disk       the filesystem /home is bound to, or NULL
 *   in_session someone is logged in: /home stays where it is
 *   released   `homes release`: /home is in RAM until the session ends
 * After homes_init() exactly one of ram/disk is set (unless memory ran
 * out: then there is no /home, and logging in says so).
 *
 * Everything here runs as root: it is the system arranging folders, not a
 * user. Lock order: homes_lock, then the accounts' store lock (through
 * accounts_set_store), then the filesystems' locks.
 */
#include "fs/logkeep.h"
#include "security/security.h"
#include "security/apps.h"
#include "session/homes.h"
#include "session/session.h"
#include "session/vault.h"
#include "boot/boot_info.h"
#include "proc/accounts.h"
#include "proc/process.h"
#include "fs/vfs.h"
#include "fs/storage.h"
#include "fs/tree.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/path_join.h"
#include "lib/klog.h"

#define MAX_MOVED  256                  /* loose entries moved at setup */

static struct mutex homes_lock = MUTEX_INIT(homes_lock, "/home");
static struct filesystem *ram;
static struct filesystem *disk;
static char disk_mount[FILE_PATH_MAX];  /* "/disk"                       */
static bool store_on_vault;             /* the accounts on /vault, /home not (K822) */
static bool disk_refused;               /* a disk took no writes (fall_back_locked) */
static bool in_session;
static bool ready;                      /* homes_init() ran           */
static bool config_bound;               /* something is mounted at /config */
static bool config_unavailable;         /* ... the read-only stand-in: the
                                         * person's Settings can't be shown */
static bool apps_bound;                 /* /InstalledApps shows the vault's apps */
static bool owned;                      /* `disk` keeps owners (ext4: the
                                         * encrypted homes): homes are
                                         * given to their accounts     */
static char session_name[64];           /* who is logged in            */
static bool released;                   /* homes_release: RAM until logout */

/* ------------------------------------------------------------ helpers -- */

static struct cred become_root(bool *switched)
{
    *switched = cred_can_switch();
    return *switched ? cred_set_current(CRED_ROOT) : CRED_ROOT;
}

static void restore(bool switched, struct cred old)
{
    if (switched)
        cred_set_current(old);
}

static int ensure_dir(const char *path)
{
    struct file_info info;
    int err = vfs_stat(path, &info);
    if (err == 0)
        return info.type == FILE_TYPE_DIR ? 0 : -ENOTDIR;
    if (err != -ENOENT)
        return err;
    err = vfs_mkdir(path);
    return err == -EEXIST ? 0 : err;
}

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

/* The first FAT32 volume at /disk, /disk1, ... that can be written and
 * may hold the system (storage_system_disk_allowed). */
/*
 * The rescue console makes no new system disk: a stick plugged in to
 * copy files onto must stay as it is (setting one up moves its loose
 * files into root's home). Only a disk that already is one is used.
 */
static bool rescue(void)
{
    return boot_cmdline_has("rescue") || session_rescue_active();
}

static char test_only_disk[FILE_PATH_MAX];  /* homes_test_only_disk (homes_lock) */

static struct filesystem *find_disk(char *path_out)
{
    char path[FILE_PATH_MAX], home[FILE_PATH_MAX];
    struct filesystem *fs;
    /* Encrypted homes (session/vault.h): those, once open, and nothing
     * else - never a FAT32 disk set up anew beside them. */
    if (vault_scan()) {
        fs = vault_ready_open() ? vfs_mounted_at(VAULT_PATH) : NULL;
        if (fs != NULL)
            strlcpy(path_out, VAULT_PATH, FILE_PATH_MAX);
        return fs;
    }
    for (size_t i = 0; vfs_mount_at_index(i, path, &fs); i++) {
        bool disk_path = strncmp(path, "/disk", 5) == 0 && strchr(path + 1, '/') == NULL;
        if (test_only_disk[0] != '\0' && strcmp(path, test_only_disk) != 0)
            continue;                   /* (a test's own disk alone) */
        if (disk_path && rescue()) {
            if (path_join(home, sizeof home, "%s/" HOMES_DISK_FOLDER, path) < 0 ||
                !exists(home))
                continue;
        }
        /* Only a volume the system disk rule allows (fs/storage.c, "THE
         * SYSTEM DISK"): a stick at /diskN that is not on the disk Kovalen
         * started from never gets the accounts, however early it came. */
        if (disk_path && !fs->read_only && strcmp(fs->type, "fat32") == 0 &&
            fs->device != NULL && vault_fat_usable(path) &&
            storage_system_disk_take(fs->device, NULL)) {
            strlcpy(path_out, path, FILE_PATH_MAX);
            return fs;
        }
    }
    return NULL;
}

int homes_delete_tree(const char *path)
{
    return tree_delete(path, NULL);     /* (fs/tree.h: batches, no links) */
}

/* Give a folder in a RAM /home to its account (a FAT disk needs nothing:
 * the place decides). */
static void give(const char *path, uint32_t uid)
{
    if (ram != NULL || owned) {
        vfs_chown(path, uid, uid);
        vfs_chmod(path, 0700);
    }
}

/* homes_lock held: NAME's home and Settings on the current place. */
static void homes_create_locked_name(const char *name)
{
    char path[FILE_PATH_MAX], settings[FILE_PATH_MAX];
    struct account_entry who;
    if (!account_by_name(name, &who) ||
        path_join(path, sizeof path, HOME_PATH "/%s", name) < 0 ||
        path_join(settings, sizeof settings, "%s/" HOME_SETTINGS, path) < 0)
        return;
    if (ensure_dir(path) == 0 && ensure_dir(settings) == 0) {
        give(path, who.uid);
        give(settings, who.uid);
    }
}

/* ------------------------------------------------------ disk set up -- */

/* Does the volume at `mount` look like one Kovalen (or anything) boots
 * from? Its boot files must stay where the firmware looks. */
static bool looks_bootable(const char *mount)
{
    static const char *const markers[] = {
        "EFI", "boot", "limine.conf", "limine-bios.sys", "bootmgr", "syslinux.cfg",
    };
    char path[FILE_PATH_MAX];
    for (size_t i = 0; i < sizeof markers / sizeof markers[0]; i++) {
        if (path_join(path, sizeof path, "%s/%s", mount, markers[i]) == 0 && exists(path))
            return true;
    }
    return false;
}

static bool same_name(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y)
            return false;
    }
    return *a == *b;
}

static bool never_moved(const char *name)
{
    static const char *const kept[] = {
        "Kovalen", "System Volume Information", "$RECYCLE.BIN", "RECYCLER", ".Trashes",
        ".Spotlight-V100", ".fseventsd",
    };
    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++)
        if (same_name(name, kept[i]))
            return true;
    return false;
}

/* The disk's loose files and folders go into root's home. */
static void move_loose_files(const char *mount, const char *root_home)
{
    if (looks_bootable(mount)) {
        klog_info("Homes: %s has boot files; its other files stay where they are "
                  "(only root can see them)", mount);
        return;
    }
    struct vfs_file *dir;
    if (vfs_open(mount, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return;
    /* The names first (moving while reading the folder could skip some). */
    char (*names)[FILE_NAME_MAX] = kmalloc(sizeof *names * MAX_MOVED);
    size_t count = 0;
    struct file_entry entry;
    while (names != NULL && count < MAX_MOVED && vfs_readdir(dir, &entry) == 1)
        if (!never_moved(entry.name))
            strlcpy(names[count++], entry.name, FILE_NAME_MAX);
    vfs_close(dir);
    size_t moved = 0;
    for (size_t i = 0; i < count; i++) {
        char from[FILE_PATH_MAX], to[FILE_PATH_MAX];
        if (path_join(from, sizeof from, "%s/%s", mount, names[i]) < 0 ||
            path_join(to, sizeof to, "%s/%s", root_home, names[i]) < 0)
            continue;
        int err = vfs_rename(from, to);
        if (err == 0)
            moved++;
        else
            klog_warn("Homes: can't move %s into root's home (%s)", from, error_name(err));
    }
    kfree(names);
    if (moved > 0)
        klog_info("Homes: %lu file(s) and folder(s) that were on %s are now in %s",
                  (uint64_t)moved, mount, root_home);
}

/*
 * homes_lock held, as root. Make `mount` a system disk if it isn't yet:
 * Kovalen/System, Kovalen/Home, Kovalen/Home/root - and the first time,
 * the loose files into root's home.
 */
static int set_up_disk(const char *mount)
{
    char kovalen[FILE_PATH_MAX], home[FILE_PATH_MAX], system[FILE_PATH_MAX];
    char root_home[FILE_PATH_MAX], old_config[FILE_PATH_MAX], root_settings[FILE_PATH_MAX];
    int err = path_join(kovalen, sizeof kovalen, "%s/Kovalen", mount);
    if (err == 0)
        err = path_join(home, sizeof home, "%s/" HOMES_DISK_FOLDER, mount);
    if (err == 0)
        err = path_join(system, sizeof system, "%s/" SYSTEM_DISK_FOLDER, mount);
    if (err == 0)
        err = path_join(root_home, sizeof root_home, "%s/root", home);
    if (err == 0)
        err = path_join(old_config, sizeof old_config, "%s/Config", kovalen);
    if (err == 0)
        err = path_join(root_settings, sizeof root_settings, "%s/" HOME_SETTINGS, root_home);
    if (err < 0) {
        klog_fail("Homes: can't set up %s (%s)", mount, error_name(err));
        return err;
    }

    bool first_time = !exists(home);
    err = ensure_dir(kovalen);
    if (err == 0)
        err = ensure_dir(system);
    if (err == 0)
        err = ensure_dir(home);
    if (err == 0)
        err = ensure_dir(root_home);
    if (err < 0) {
        klog_fail("Homes: can't set up %s (%s)", mount, error_name(err));
        return err;
    }
    if (owned) {
        /* Real owners: the layout's, as FAT32 shows them by place. */
        vfs_chown(kovalen, UID_ROOT, GID_ROOT);
        vfs_chmod(kovalen, 0711);
        vfs_chown(home, UID_ROOT, GID_ROOT);
        vfs_chmod(home, 0755);
        vfs_chown(system, SECURITY_SERVICE_UID, SECURITY_SERVICE_UID);
        vfs_chmod(system, 0700);
        vfs_chown(root_home, UID_ROOT, GID_ROOT);
        vfs_chmod(root_home, 0700);
        first_time = false;
    }
    if (first_time) {
        klog_info("Homes: setting up %s for accounts (first time)", mount);
        move_loose_files(mount, root_home);
        /* The settings everyone shared until now: root's. */
        if (exists(old_config) && !exists(root_settings) &&
            vfs_rename(old_config, root_settings) == 0)
            klog_info("Homes: %s is now root's settings", old_config);
        vfs_sync_all();
    }
    return 0;
}

/* homes_lock held: the installed apps (security/apps.h) live on the
 * encrypted homes only - the persistent partition - never on a FAT32
 * disk nor in RAM. /InstalledApps shows its Kovalen/Apps. */
static void attach_apps(struct filesystem *fs, const char *mount)
{
    char folder[FILE_PATH_MAX];
    int err = path_join(folder, sizeof folder, "%s/" APPS_DISK_FOLDER, mount);
    if (err == 0)
        err = ensure_dir(folder);
    if (err == 0 && (err = vfs_chown(folder, UID_ROOT, GID_ROOT)) == 0)
        err = vfs_chmod(folder, 0755);
    if (err == 0)
        err = ensure_dir(APPS_PATH);
    if (err == 0)
        err = vfs_bind(APPS_PATH, folder);
    if (err < 0) {
        klog_warn("Homes: no %s (%s): apps can't be installed", APPS_PATH, error_name(err));
        return;
    }
    apps_bound = true;
    apps_attach(fs, APPS_PATH);
}

static void detach_apps(void)
{
    apps_detach();
    if (apps_bound) {
        int err = vfs_unmount(APPS_PATH);
        if (err < 0)
            klog_warn("Homes: %s stays (%s)", APPS_PATH, error_name(err));
        else
            apps_bound = false;
    }
}

/* homes_lock held, nobody logged in. Put /home on `fs` (mounted at
 * `mount`). */
static int use_disk(struct filesystem *fs, const char *mount)
{
    owned = strcmp(fs->type, "ext4") == 0;
    int err = set_up_disk(mount);
    char folder[FILE_PATH_MAX] = "", system[FILE_PATH_MAX] = "";
    if (err == 0)
        err = path_join(folder, sizeof folder, "%s/" HOMES_DISK_FOLDER, mount);
    if (err == 0)
        err = path_join(system, sizeof system, "%s/" SYSTEM_DISK_FOLDER, mount);
    if (err == 0 && ram != NULL) {
        err = vfs_unmount(HOME_PATH);
        if (err == 0)
            ram = NULL;     /* (the RAM filesystem is freed by vfs_unmount) */
    }
    if (err == 0)
        err = ensure_dir(HOME_PATH);
    if (err == 0)
        err = vfs_bind(HOME_PATH, folder);
    if (err < 0) {
        klog_warn("Homes: can't show %s as /home (%s)", folder[0] ? folder : mount,
                  error_name(err));
        return err;
    }
    disk = fs;
    disk_refused = false;
    strlcpy(disk_mount, mount, sizeof disk_mount);
    klog_ok("Homes: /home is %s", folder);
    /* The apps' folder before the store: reading the list finishes an
     * install a power cut interrupted (security/apps.c). */
    if (owned && strcmp(mount, VAULT_PATH) == 0)
        attach_apps(fs, mount);
    /* The security store first (security/store.c): the accounts are
     * saved through it. */
    store_on_vault = false;             /* (attached here anew: K822) */
    security_store_attach(fs, mount, SYSTEM_DISK_FOLDER);
    logkeep_attach(mount);              /* the kernel's log too (fs/logkeep.h) */
    err = accounts_set_store(system);
    if (err < 0)
        klog_warn("Homes: the accounts can't be kept on the disk (%s); "
                  "only in memory until shutdown", error_name(err));
    if (owned)
        vault_homes_switched();         /* the old FAT32 folders go */
    return 0;
}

/*
 * THE ACCOUNTS ON THE ENCRYPTED HOMES BEFORE /home MOVES (K822). Keep
 * files on a system with /home in memory makes the volume, copies the
 * homes and then moves /home and /config onto it - which waits for the
 * next login while any file is open in memory's /home. The accounts can't
 * wait: the volume opens with root's new password at the next start, and
 * an accounts file missing there means a fresh boot's defaults - root's
 * password refused. So the accounts (and the security store with them)
 * go onto the volume before it is marked ready, and stay there while
 * /home is still in memory. `store_on_vault` says so; it ends when
 * use_disk() takes the volume for /home too, or the homes go back to
 * memory (to_memory_locked: the volume is about to close).
 */

/* homes_lock held: the accounts and the security store back in memory. */
static void store_off_vault_locked(void)
{
    if (!store_on_vault)
        return;
    store_on_vault = false;
    security_store_detach();
    accounts_set_store(NULL);
}

int homes_keep_accounts_on_vault(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    struct filesystem *fs = vfs_mounted_at(VAULT_PATH);
    char system[FILE_PATH_MAX];
    int err = fs == NULL ? -ENOENT : disk != NULL ? -EALREADY : 0;
    if (err == 0)
        err = path_join(system, sizeof system, VAULT_PATH "/" SYSTEM_DISK_FOLDER);
    if (err == 0) {
        security_store_attach(fs, VAULT_PATH, SYSTEM_DISK_FOLDER);
        store_on_vault = true;
        err = accounts_set_store(system);
    }
    /* accountk writes what it has in memory onto a store with no accounts
     * file (accounts_reload); read it back: the volume must not be marked
     * ready without them. (No account service: nothing to keep.) */
    if (err == 0 && accounts_service_attached()) {
        void *data = NULL;
        size_t size = 0;
        err = security_store_read(ACCOUNTS_FILE, ACCOUNT_SVC_FILE_MAX, &data, &size);
        if (err == 0 && size == 0)
            err = -EIO;
        kfree(data);
    }
    if (err < 0 && err != -EALREADY)
        store_off_vault_locked();
    if (err == -EALREADY)
        err = 0;                        /* (/home is on a disk: use_disk keeps them) */
    mutex_unlock(&homes_lock);
    restore(switched, old);
    if (err < 0)
        klog_warn("Homes: the accounts can't be written onto the encrypted homes (%s)",
                  error_name(err));
    return err;
}

void homes_accounts_off_vault(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    if (disk == NULL)
        store_off_vault_locked();
    mutex_unlock(&homes_lock);
    restore(switched, old);
}

/* homes_lock held. /home in RAM. */
static int use_ram(void)
{
    if (ram != NULL)
        return 0;
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    if (fs == NULL)
        return -ENOMEM;
    ramfs_make_private(fs);
    int err = ensure_dir(HOME_PATH);
    if (err == 0)
        err = vfs_mount(HOME_PATH, fs);
    if (err < 0) {
        mutex_lock(&fs->lock);
        fs->ops->unmount(fs);
        mutex_unlock(&fs->lock);
        kfree(fs);
        klog_fail("Homes: no /home at all (%s)", error_name(err));
        return err;
    }
    ram = fs;
    owned = false;
    ensure_dir(HOME_PATH "/root");
    give(HOME_PATH "/root", UID_ROOT);
    security_store_detach();
    accounts_set_store(NULL);
    if (vault_present())
        klog_info("Homes: the homes are encrypted: they open when someone logs in (until "
                  "then /home is in memory)");
    else
        klog_info("Homes: no FAT32 disk to keep them on: /home and the accounts are in "
                  "memory until shutdown (see `format`, `mount`, `homes`)");
    return 0;
}

/*
 * homes_lock held: use_disk() failed on the disk find_disk() gave (`fs`;
 * NULL: there was none), with `err`: /home goes into memory. A disk that
 * takes no writes - it went read-only (its writes kept failing: the block
 * cache keeps them), it is full - is not "no disk" for the accounts
 * (K1022): told plainly, every change to them is refused as unsaved
 * rather than reported done and forgotten at the next start (a password
 * changed at the login screen would come back as the old one). The
 * accounts on the encrypted homes (store_on_vault) stay where they are.
 */
static void fall_back_locked(struct filesystem *fs, int err)
{
    use_ram();
    if (store_on_vault)
        return;
    bool refused = fs != NULL && (err == -EROFS || err == -EIO || err == -ENOSPC);
    bool news = refused && !disk_refused;   /* (said once, not at each login) */
    disk_refused = refused;
    if (news)
        klog_fail("Homes: the system disk takes no writes (%s): no change to the accounts "
                  "can be saved until it does (Disks, `disk retry`)", error_name(err));
    accounts_store_refused(refused);
}

/* homes_lock held: a disk if there is one now (and nobody is logged in).
 * Encrypted homes that opened replace a FAT32 disk or RAM. */
static int leave_locked(void);

static void choose_locked(void)
{
    if (!ready)
        return;
    if (in_session)
        return;                         /* (vault.c moves it at once when it opens) */
    if (disk != NULL && !owned && vault_ready_open()) {
        int err = leave_locked();
        if (err < 0) {
            klog_warn("Homes: /home can't leave %s for the encrypted homes yet (%s)",
                      disk_mount, error_name(err));
            return;
        }
    }
    /* The disk the homes are on no longer passes the system disk rule (a
     * twin of the boot stick turned up: block.c, TWINS OF THE BOOT DISK):
     * they leave it now, between sessions, and stay in memory. */
    const char *why = NULL;
    if (disk != NULL && !owned && disk->device != NULL &&
        !storage_system_disk_allowed(disk->device, &why)) {
        klog_fail("Homes: %s is no longer taken for the system disk (%s): /home and the "
                  "accounts go into memory", disk_mount, why);
        int err = leave_locked();
        if (err < 0) {
            klog_warn("Homes: /home can't leave %s yet (%s)", disk_mount, error_name(err));
            return;
        }
        use_ram();
        accounts_store_refused(true);
        return;
    }
    if (disk != NULL)
        return;
    char mount[FILE_PATH_MAX];
    struct filesystem *fs = find_disk(mount);
    int err = fs != NULL ? use_disk(fs, mount) : -ENOENT;
    if (err == 0)
        return;
    fall_back_locked(fs, err);
}

/* homes_lock held: /home leaves where it is (the disk's binds, or the RAM
 * file system: -EBUSY while files are open there). /config too. */
static int leave_locked(void)
{
    if (config_bound) {
        int err = vfs_unmount(CONFIG_PATH);
        if (err < 0)
            return err;
        config_bound = false;
    }
    if (disk != NULL) {
        logkeep_detach();
        security_store_detach();
        int err = vfs_unmount(HOME_PATH);
        if (err < 0) {
            security_store_attach(disk, disk_mount, SYSTEM_DISK_FOLDER);
            logkeep_attach(disk_mount);
            return err;
        }
        detach_apps();
        disk = NULL;
        disk_mount[0] = '\0';
        owned = false;
    } else if (ram != NULL) {
        int err = vfs_unmount(HOME_PATH);
        if (err < 0)
            return err;
        ram = NULL;
    }
    return 0;
}

/*
 * homes_lock held: /config is NOT the person's Settings - their home or
 * its Settings folder could not be made, or the bind was refused. Then
 * /config is an empty READ-ONLY folder (a RAM file system marked so) for
 * the rest of the session, never a writable stray folder: a program
 * saving its settings gets -EROFS and can say so, instead of "saving"
 * them somewhere that is gone at the next login. The person is told:
 * LOGIN_FLAG_NO_SETTINGS (abi/syscall.h), which the desktop shows as a
 * notification, and the log. 0, or why not even that (then there is no
 * /config: writes there fail all the same).
 */
static int config_stand_in_locked(void)
{
    config_unavailable = true;
    struct filesystem *fs = ramfs_create(UID_ROOT, GID_ROOT, 0555);
    if (fs == NULL)
        return -ENOMEM;
    fs->read_only = true;
    int err = ensure_dir(CONFIG_PATH);
    if (err == 0)
        err = vfs_mount(CONFIG_PATH, fs);
    if (err < 0) {
        mutex_lock(&fs->lock);
        fs->ops->unmount(fs);
        mutex_unlock(&fs->lock);
        kfree(fs);
        return err;
    }
    config_bound = true;                /* (unmounted like the bind) */
    return 0;
}

/* homes_lock held, in a session: /config shows `name`'s Settings - or,
 * when that can't be (`home_ok` false: the home couldn't be made), the
 * read-only stand-in above. What was at /config goes first. 0, or why
 * the Settings are not shown. */
static int show_config_locked(const char *name, bool home_ok)
{
    if (config_bound) {
        int err = vfs_unmount(CONFIG_PATH);
        if (err < 0)
            return err;                 /* (in use: it stays as it is) */
        config_bound = false;
    }
    config_unavailable = false;
    char settings[FILE_PATH_MAX];
    int err = home_ok ? path_join(settings, sizeof settings, HOME_PATH "/%s/" HOME_SETTINGS,
                                  name)
                      : -ENOENT;
    if (err == 0)
        err = ensure_dir(CONFIG_PATH);
    if (err == 0)
        err = vfs_bind(CONFIG_PATH, settings);
    if (err == 0) {
        config_bound = true;
        return 0;
    }
    int stand_in = config_stand_in_locked();
    klog_warn("Homes: %s's Settings can't be shown as /config (%s); settings can't be "
              "saved in this session (%s)", name, error_name(err),
              stand_in == 0 ? "/config is read-only" : "there is no /config");
    return err;
}

/* homes_lock held, after a forced move: /config shows the logged-in
 * person's Settings again (also when it was the read-only stand-in: the
 * new place may have them). */
static void rebind_config_locked(void)
{
    if (!in_session || (config_bound && !config_unavailable) || session_name[0] == '\0')
        return;
    show_config_locked(session_name, true);
}

/* homes_lock held: /home (and /config) leave the disk for RAM, whatever
 * disks there are; the logged-in person's home is made there. */
static int to_memory_locked(void)
{
    int err = disk != NULL ? leave_locked() : 0;
    if (err < 0)
        return err;
    store_off_vault_locked();           /* (the volume closes next: K822) */
    err = use_ram();
    if (err == 0 && session_name[0] != '\0')
        homes_create_locked_name(session_name);
    rebind_config_locked();
    return err;
}

/*
 * The programs with a file open on `fs` (or started from a file there):
 * "notepad (12), files (14)" into out. How many.
 */
static size_t holders(struct filesystem *fs, char *out, size_t size)
{
    struct process_entry *list = kmalloc(sizeof *list * 64);
    size_t found = 0, used = 0;
    if (size > 0)
        out[0] = '\0';
    if (list == NULL)
        return 0;
    int64_t after = 0;
    for (;;) {
        size_t count = process_list(list, 64, after);
        for (size_t i = 0; i < count; i++) {
            after = list[i].pid;
            struct process *p = process_find(list[i].pid);
            if (p == NULL)
                continue;
            bool holds = false;
            uint64_t flags = spin_lock_irqsave(&p->handles.lock);
            for (size_t h = 0; h < HANDLE_TABLE_SIZE && !holds; h++) {
                struct kobject *o = p->handles.slots[h].object;
                holds = o != NULL && o->type == KOBJECT_FILE &&
                        ((struct vfs_file *)o)->fs == fs;
            }
            spin_unlock_irqrestore(&p->handles.lock, flags);
            if (!holds) {
                rwsem_read_lock(&p->memory_lock);
                holds = p->image_file != NULL && p->image_file->fs == fs;
                rwsem_read_unlock(&p->memory_lock);
            }
            process_put(p);
            if (!holds)
                continue;
            found++;
            if (used < size) {
                int n = ksnprintf(out + used, size - used, "%s%s (%ld)", found > 1 ? ", " : "",
                                  list[i].name, list[i].pid);
                used += n > 0 ? (size_t)n : 0;
                if (used >= size)
                    used = size;        /* cut: ksnprintf answers what it wanted (K989) */
            }
        }
        if (count < 64)
            break;
    }
    kfree(list);
    return found;
}

/* -------------------------------------------------------------- API -- */

size_t homes_holders(struct filesystem *fs, char *out, size_t size)
{
    return holders(fs, out, size);
}

int homes_to_memory(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    int err = to_memory_locked();
    mutex_unlock(&homes_lock);
    restore(switched, old);
    return err;
}

int homes_release(char *busy, size_t size)
{
    if (size > 0)
        busy[0] = '\0';
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    struct filesystem *fs = disk;
    bool encrypted = owned;
    int err = fs == NULL ? -ENOENT : 0;
    if (err == 0 && holders(fs, busy, size) > 0)
        err = -EBUSY;
    if (err == 0) {
        /* Everything onto the disk first. */
        vfs_sync_all();
        if (!encrypted)
            err = to_memory_locked();
    }
    if (err == 0)
        released = true;
    mutex_unlock(&homes_lock);
    if (err == 0 && encrypted) {
        err = vault_lock(true);         /* (it calls homes_to_memory) */
        if (err < 0) {
            holders(fs, busy, size);    /* (may be empty: a kernel's file) */
            mutex_lock(&homes_lock);
            released = false;
            mutex_unlock(&homes_lock);
        }
    }
    if (err == 0)
        klog_info("Homes: released: /home and /config are in memory until the next login");
    vfs_sync_all();
    restore(switched, old);
    return err;
}

bool homes_released(void)
{
    mutex_lock(&homes_lock);
    bool r = released;
    mutex_unlock(&homes_lock);
    return r;
}

int homes_reattach(void)
{
    vault_look_again();
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    int err = 0;
    if (!released) {
        err = -EALREADY;
    } else if (vault_scan()) {
        /* Encrypted: the password opens it (vault_before_password_check
         * moves /home onto it, even in a session). */
        released = false;
    } else {
        struct filesystem *fs = NULL;
        char mount[FILE_PATH_MAX];
        fs = find_disk(mount);
        if (fs == NULL) {
            err = -ENOENT;
        } else {
            err = ram != NULL ? leave_locked() : 0;
            if (err == 0)
                err = use_disk(fs, mount);
            if (err < 0 && disk == NULL)
                fall_back_locked(fs, err);
            if (session_name[0] != '\0')
                homes_create_locked_name(session_name);
            rebind_config_locked();
            if (err == 0)
                released = false;
        }
    }
    bool on_disk = disk != NULL;
    mutex_unlock(&homes_lock);
    if (on_disk)
        accounts_reload();
    restore(switched, old);
    return err;
}

int homes_use_vault_now(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    struct filesystem *fs = vault_ready_open() ? vfs_mounted_at(VAULT_PATH) : NULL;
    int err = fs == NULL ? -ENOENT : 0;
    if (err == 0 && disk != fs) {
        err = leave_locked();
        if (err == 0)
            err = use_disk(fs, VAULT_PATH);
        if (err < 0 && disk == NULL && ram == NULL)
            use_ram();
        if (session_name[0] != '\0')
            homes_create_locked_name(session_name);
        rebind_config_locked();
    }
    mutex_unlock(&homes_lock);
    if (err == 0)
        accounts_reload();
    restore(switched, old);
    return err;
}

void homes_leave_vault(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    if (disk == NULL)
        store_off_vault_locked();       /* (the volume closes next: K822) */
    if (disk != NULL && owned && leave_locked() == 0) {
        bool was = in_session;
        in_session = false;
        choose_locked();
        in_session = was;
        rebind_config_locked();
    }
    mutex_unlock(&homes_lock);
    restore(switched, old);
}

void homes_test_choose(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    bool was = in_session;
    in_session = false;
    if (disk == NULL)
        leave_locked();                 /* (/config's bind into RAM's /home first) */
    choose_locked();
    in_session = was;
    rebind_config_locked();
    bool on_disk = disk != NULL;
    mutex_unlock(&homes_lock);
    if (on_disk)
        accounts_reload();
    restore(switched, old);
}

void homes_test_only_disk(const char *mount)
{
    mutex_lock(&homes_lock);
    strlcpy(test_only_disk, mount != NULL ? mount : "", sizeof test_only_disk);
    mutex_unlock(&homes_lock);
}

void homes_init(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    ready = true;
    choose_locked();
    mutex_unlock(&homes_lock);
    restore(switched, old);
}

void homes_refresh(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    choose_locked();
    bool on_disk = disk != NULL;
    mutex_unlock(&homes_lock);
    if (on_disk)
        accounts_reload();
    restore(switched, old);
}

void homes_attach(void)
{
    /* Only between sessions: a session's home doesn't move under it. */
    homes_refresh();
}

int homes_detach(struct filesystem *fs)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    int err = 0;
    /* The accounts on /vault while /home waits (K822), and /vault is the
     * one leaving (unmounted, or its stick pulled): they come off it
     * first, or the store would name a file system that is gone (the
     * fresh review). */
    if (store_on_vault && fs != NULL && fs == vfs_mounted_at(VAULT_PATH))
        store_off_vault_locked();
    if (disk == fs) {
        if (in_session) {
            err = -EBUSY;
        } else {
            logkeep_detach();
            security_store_detach();
            err = vfs_unmount(HOME_PATH);       /* the bind only */
            if (err == 0) {
                disk = NULL;
                disk_mount[0] = '\0';
                owned = false;
                klog_info("Homes: the disk is leaving; /home is in memory now");
                use_ram();
            } else {
                security_store_attach(disk, disk_mount, SYSTEM_DISK_FOLDER);  /* it stays */
                logkeep_attach(disk_mount);
            }
        }
    }
    mutex_unlock(&homes_lock);
    restore(switched, old);
    return err;
}

int homes_create(const char *name, uint32_t uid)
{
    char path[FILE_PATH_MAX], settings[FILE_PATH_MAX];
    if (path_join(path, sizeof path, HOME_PATH "/%s", name) < 0 ||
        path_join(settings, sizeof settings, "%s/" HOME_SETTINGS, path) < 0)
        return -ENAMETOOLONG;
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    int err = disk == NULL && ram == NULL ? -ENOENT : ensure_dir(path);
    if (err == 0)
        err = ensure_dir(settings);
    if (err == 0) {
        give(path, uid);
        give(settings, uid);
    }
    mutex_unlock(&homes_lock);
    restore(switched, old);
    return err;
}

static void (*retire_test_hook)(void);  /* tests (K992): as the deleting starts */

void homes_test_retire_hook(void (*hook)(void))
{
    __atomic_store_n(&retire_test_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool homes_test_retire_hook_disarm(void)
{
    return __atomic_exchange_n(&retire_test_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

int homes_retire(const char *name, bool delete_files, char *kept_as, size_t size)
{
    char path[FILE_PATH_MAX];
    if (path_join(path, sizeof path, HOME_PATH "/%s", name) < 0)
        return -ENAMETOOLONG;
    if (kept_as != NULL && size > 0)
        kept_as[0] = '\0';
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    int err = 0;
    char doomed[FILE_PATH_MAX];
    doomed[0] = '\0';
    if (!exists(path)) {
        err = 0;
    } else if (delete_files) {
        /* Out of the way first, deleted after (audit 8, K992): a whole
         * home can take minutes, and homes_lock held all that time kept
         * the next login (and with it every SYS_SESSION call) waiting.
         * The new name can never be an account's ('.' isn't allowed), so
         * what a failed delete leaves is root's and nobody's home - even
         * on FAT32, where a home's owner comes from its folder's name. */
        err = -EEXIST;
        for (int n = 1; n < 100 && err == -EEXIST; n++) {
            int made = n == 1 ? path_join(doomed, sizeof doomed, "%s.deleting", path)
                              : path_join(doomed, sizeof doomed, "%s.deleting%d", path, n);
            err = made < 0 ? made : exists(doomed) ? -EEXIST : vfs_rename(path, doomed);
        }
        if (err == 0) {
            give(doomed, UID_ROOT);
        } else {
            doomed[0] = '\0';
            err = tree_delete(path, NULL);  /* can't be moved (open on FAT): here */
        }
    } else {
        /* "NAME.old" can never be an account's name ('.' isn't allowed),
         * so the files stay root's - even if NAME is made again later. */
        char new_path[FILE_PATH_MAX];
        err = -EEXIST;
        for (int n = 1; n < 100 && err == -EEXIST; n++) {
            int made = n == 1 ? path_join(new_path, sizeof new_path, "%s.old", path)
                              : path_join(new_path, sizeof new_path, "%s.old%d", path, n);
            err = made < 0 ? made : exists(new_path) ? -EEXIST : vfs_rename(path, new_path);
        }
        if (err == 0) {
            give(new_path, UID_ROOT);
            if (kept_as != NULL)
                strlcpy(kept_as, new_path, size);
        }
    }
    mutex_unlock(&homes_lock);
    if (doomed[0] != '\0') {
        void (*hook)(void) = __atomic_exchange_n(&retire_test_hook, NULL, __ATOMIC_ACQ_REL);
        if (hook != NULL)
            hook();
        err = tree_delete(doomed, NULL);
    }
    restore(switched, old);
    return err;
}

int homes_session_begin(const char *name, uint32_t uid, char *home_out)
{
    mutex_lock(&homes_lock);            /* its readers hold it (audit 8, K996) */
    strlcpy(session_name, name, sizeof session_name);
    mutex_unlock(&homes_lock);
    char settings[FILE_PATH_MAX];
    if (path_join(home_out, FILE_PATH_MAX, HOME_PATH "/%s", name) < 0 ||
        path_join(settings, sizeof settings, "%s/" HOME_SETTINGS, home_out) < 0)
        return -ENAMETOOLONG;
    homes_refresh();
    int made = homes_create(name, uid);
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    if (made < 0)
        klog_warn("Homes: %s's home or Settings folder can't be made (%s)", name,
                  error_name(made));
    /* Logging in still works without them: /config is then read-only
     * and the person is told (show_config_locked). */
    show_config_locked(name, made == 0);
    in_session = true;
    mutex_unlock(&homes_lock);
    int err = 0;
    restore(switched, old);
    return err;
}

void homes_session_end(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    mutex_lock(&homes_lock);
    if (config_bound) {
        int err = vfs_unmount(CONFIG_PATH);
        if (err == 0)
            config_bound = false;
        else
            klog_warn("Homes: /config is still in use (%s)", error_name(err));
    }
    in_session = false;
    config_unavailable = false;
    session_name[0] = '\0';
    bool was_released = released;
    released = false;
    bool encrypted = disk != NULL && owned;
    mutex_unlock(&homes_lock);
    if (was_released)
        vault_look_again();             /* the next login finds it again */
    /* Encrypted homes: locked until the next login (vault.h). */
    if (encrypted && vault_lock(false) < 0) {
        char busy[160];
        mutex_lock(&homes_lock);
        struct filesystem *fs = disk;
        size_t n = fs != NULL ? holders(fs, busy, sizeof busy) : 0;
        mutex_unlock(&homes_lock);
        klog_warn("Homes: the encrypted homes stay open after the logout: %s%s", n > 0 ?
                  "files are open there - " : "something still uses them",
                  n > 0 ? busy : "");
    }
    restore(switched, old);
}

bool homes_config_missing(void)
{
    mutex_lock(&homes_lock);
    bool missing = in_session && config_unavailable;
    mutex_unlock(&homes_lock);
    return missing;
}

bool homes_where(char *out, size_t size)
{
    mutex_lock(&homes_lock);
    bool kept = disk != NULL;
    if (kept)
        kept = path_join(out, size, "%s/" HOMES_DISK_FOLDER, disk_mount) == 0;
    else if (size > 0)
        out[0] = '\0';
    mutex_unlock(&homes_lock);
    return kept;
}
