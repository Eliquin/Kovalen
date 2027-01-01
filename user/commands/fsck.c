/*
 * fsck - check a volume, and repair it (G8d stage 4: the kernel shell's
 * `fsck`, as a program; the rescue console keeps its own).
 *
 *   fsck DIRECTORY|DEVICE [repair]   e.g. 'fsck /disk1', 'fsck usb0p1 repair'
 *
 * A front end to 'disk check': the check is a job of the kernel's disk
 * manager (fs/diskman.c), the one the Disks app runs - FAT32/16/12 checked
 * and repaired (mounted or not), exFAT checked and repaired unmounted (it
 * is unmounted for the repair and mounted again after), ext4 checked while
 * mounted (Kovalen doesn't repair ext4). A check only reads and anyone may
 * run one; a repair is root's, and --preview says what it would do.
 *
 * A DIRECTORY is turned into the device mounted there (VOLUME_MOUNTS), so
 * 'fsck /disk1' and 'fsck usb0p1' are the same.
 */
#include "command.h"
#include "lib/errno.h"

#define MOUNTS_MAX 64

static struct command c = {
    .name = "fsck",
    .group = HELP_GROUP_STORAGE,
    .usage = "fsck DIRECTORY|DEVICE [repair]",
    .about = "Checks the volume at DIRECTORY (or on DEVICE, like usb0p1) for damage; with\n"
             "'repair', fixes what can be fixed (root). FAT32 and exFAT are repaired, ext4\n"
             "only checked. The same as 'disk check DEVICE [repair]'.",
    .options = COMMAND_PREVIEW,
};

/* The device mounted at `word` (a directory), in `device` (16 bytes).
 * Already said why not, if not. */
static bool device_at(const char *word, char *device)
{
    char path[FILE_PATH_MAX];
    if (command_path(&c, word, path) < 0)
        return false;
    static struct volume_mount mounts[MOUNTS_MAX];
    long n = volume_mounts(mounts, MOUNTS_MAX);
    if (n < 0) {
        command_error(&c, (int)n, "can't read the mount list: %s", error_name((int)n));
        return false;
    }
    for (long i = 0; i < n && i < MOUNTS_MAX; i++) {
        mounts[i].path[sizeof mounts[i].path - 1] = '\0';
        mounts[i].device[sizeof mounts[i].device - 1] = '\0';
        if (strcmp(mounts[i].path, path) != 0)
            continue;
        if (mounts[i].device[0] == '\0') {
            command_error(&c, -EINVAL, "%s isn't on a disk (it is %s); there is nothing to "
                          "check", path, (mounts[i].flags & VOLUME_MOUNT_BIND)
                                         ? "another folder shown there" : "kept in memory");
            return false;
        }
        memcpy(device, mounts[i].device, sizeof mounts[i].device);
        return true;
    }
    command_error(&c, -ENOENT, "nothing is mounted at %s ('df' shows what is)", path);
    return false;
}

static int selftest(void)
{
    int failures = 0;
    static char out[4096];
    const char *bare[] = { "fsck" };
    COMMAND_CHECK(failures, command_run_capture(bare, 1, out, sizeof out) == 2, "usage");
    const char *word[] = { "fsck", "usb0p1", "fix" };
    COMMAND_CHECK(failures, command_run_capture(word, 3, out, sizeof out) == 2,
                  "only 'repair' follows the volume");
    const char *none[] = { "fsck", "/no-such-mount-point" };
    COMMAND_CHECK(failures, command_run_capture(none, 2, out, sizeof out) == 1 &&
                            command_contains(out, "nothing is mounted"),
                  "a directory where nothing is mounted");
    const char *gone[] = { "fsck", "nosuchdisk9p1" };
    COMMAND_CHECK(failures, command_run_capture(gone, 2, out, sizeof out) == 1 &&
                            command_contains(out, "no disk"),
                  "an unknown device, said by disk check");
    printf("fsck selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc < 2 || argc > 3)
        return command_usage(&c, "one directory or device, then maybe 'repair'");
    bool repair = argc == 3;
    if (repair && strcmp(argv[2], "repair") != 0)
        return command_usage(&c, "'%s': only 'repair' may follow the volume", argv[2]);
    char device[sizeof ((struct volume_mount *)0)->device];
    const char *target = argv[1];
    if (strchr(target, '/') != NULL || strcmp(target, ".") == 0 || strcmp(target, "..") == 0) {
        if (!device_at(target, device))
            return command_end(&c);
        target = device;
    }
    const char *run[5];
    size_t n = 0;
    run[n++] = "disk";
    if (c.preview)
        run[n++] = "--preview";
    run[n++] = "check";
    run[n++] = target;
    if (repair)
        run[n++] = "repair";
    int code = 1;
    int err = command_run_foreground(run, n, &code);
    if (err < 0) {
        command_error(&c, err, "can't run disk: %s", error_name(err));
        return command_end(&c);
    }
    command_end(&c);
    return code;
}
