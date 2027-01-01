/*
 * umount - unmount a volume (G8d stage 4: the kernel shell's `umount`, as
 * a program).
 *
 *   umount DIRECTORY|DEVICE
 *
 * Root unmounts any file system (VOLUME_UNMOUNT); the person logged in
 * unmounts their USB drives, which is an eject (VOLUME_EJECT): written out
 * and left unmounted until it is mounted or plugged in again.
 */
#include "volume_words.h"

static struct command c = {
    .name = "umount",
    .group = HELP_GROUP_STORAGE,
    .usage = "umount DIRECTORY|DEVICE",
    .about = "Unmounts the volume at DIRECTORY, or DEVICE's ('df' shows what is mounted).",
    .options = 0,
};

static int selftest(void)
{
    int failures = 0;
    char out[2048];
    const char *none[] = { "umount", "/no-such-mount-point" };
    COMMAND_CHECK(failures, command_run_capture(none, 2, out, sizeof out) == 1,
                  "nothing mounted there");
    const char *bare[] = { "umount" };
    COMMAND_CHECK(failures, command_run_capture(bare, 1, out, sizeof out) == 2, "usage");
    printf("umount selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc != 2)
        return command_usage(&c, "one directory or device");
    char path[FILE_PATH_MAX];
    int err = volume_mount_point(&c, argv[1], path);
    if (err > 0)
        return command_end(&c);
    if (err == 0) {
        struct account_entry me;
        bool root = identity(&me) == 0 && me.uid == 0;
        err = root ? volume_unmount(path) : volume_eject(path);
    }
    if (err == 0)
        command_print(&c, "Unmounted %s\n", path);
    else
        volume_say_refusal(&c, "unmount", argv[1], err);
    return command_end(&c);
}
