/*
 * mount - mount a drive's file system (G8d stage 4: the kernel shell's
 * `mount`, as a program).
 *
 *   mount                    what is mounted where (runs df)
 *   mount DEVICE             at the next free /diskN
 *   mount DEVICE DIRECTORY   root only: at DIRECTORY (an empty folder, or a
 *                            new /NAME)
 *
 * The kernel decides who may: root any drive, the person logged in their
 * USB drives (VOLUME_MOUNT), never an agent.
 */
#include "volume_words.h"

static struct command c = {
    .name = "mount",
    .group = HELP_GROUP_STORAGE,
    .usage = "mount [DEVICE [DIRECTORY]]",
    .about = "Mounts DEVICE's file system at the next free /diskN, or (root) at DIRECTORY.\n"
             "With no DEVICE, shows what is mounted where. 'disks' lists the devices.",
    .options = 0,
};

static int selftest(void)
{
    int failures = 0;
    char out[8192];
    const char *list[] = { "mount" };
    COMMAND_CHECK(failures, command_run_capture(list, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Mounted on"),
                  "no device: the mount list");
    const char *none[] = { "mount", "nosuchdevice9" };
    COMMAND_CHECK(failures, command_run_capture(none, 2, out, sizeof out) == 1 &&
                            command_contains(out, "no device"),
                  "an unknown device");
    const char *many[] = { "mount", "a", "b", "c" };
    COMMAND_CHECK(failures, command_run_capture(many, 4, out, sizeof out) == 2, "usage");
    printf("mount selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc == 1) {
        const char *df[] = { "df" };
        int code = 1;
        int err = command_run_foreground(df, 1, &code);
        if (err < 0) {
            command_error(&c, err, "can't run df");
            return command_end(&c);
        }
        return code;
    }
    if (argc > 3)
        return command_usage(&c, "a device and at most one directory");
    const char *name = argv[1];
    struct volume_device dev;
    if (!volume_find_device(name, &dev)) {
        command_error(&c, -ENODEV, "no device '%s' ('disks' lists them)", name);
        return command_end(&c);
    }
    if (dev.path[0] != '\0') {
        command_error(&c, -EBUSY, "%s is already mounted at %s", name, dev.path);
        return command_end(&c);
    }
    char where[FILE_PATH_MAX] = "";
    int err;
    if (argc == 3) {
        if (command_path(&c, argv[2], where) < 0)
            return command_end(&c);
        err = volume_mount_at(name, where);
        if (err == -EPERM) {
            command_error(&c, err, "only root picks the directory; 'mount %s' mounts it at "
                          "the next free /diskN", name);
            return command_end(&c);
        }
    } else {
        err = volume_mount(name, where);
    }
    if (err == -EPERM)
        command_error(&c, err, "%s isn't a USB drive; only root mounts the computer's own "
                      "disks", name);
    else if (err == -EACCES)
        command_error(&c, err, "an agent may not mount drives");
    else if (err == -ENODEV)
        command_error(&c, err, "no device '%s' ('disks' lists them)", name);
    else if (err == -EINVAL && argc == 2)
        command_error(&c, err, "%s holds no file system Kovalen can read (FAT, NTFS, exFAT, "
                      "ext4)", name);
    else if (err == -EINVAL)
        command_error(&c, err, "can't mount %s at %s: it must be an empty folder or a new "
                      "/NAME", name, where);
    else if (err < 0)
        command_fail(&c, "mount", name, err);
    else
        command_print(&c, "%s mounted at %s\n", name, where);
    return command_end(&c);
}
