/*
 * eject - make a drive safe to pull out (G8d stage 4: the kernel shell's
 * `eject`, as a program).
 *
 *   eject DIRECTORY|DEVICE    e.g. 'eject /disk1', 'eject usb1p1'
 *
 * Everything written, unmounted, and left unmounted (automount skips it)
 * until it is plugged in again. Root ejects any drive's volume, the person
 * logged in their USB drives (the kernel's rule, as the Files app's Eject).
 */
#include "volume_words.h"

static struct command c = {
    .name = "eject",
    .group = HELP_GROUP_STORAGE,
    .usage = "eject DIRECTORY|DEVICE",
    .about = "Writes out and unmounts the drive at DIRECTORY (or DEVICE) so it can be\n"
             "pulled out safely. 'df' shows what is mounted.",
    .options = 0,
};

static int selftest(void)
{
    int failures = 0;
    char out[2048];
    const char *root[] = { "eject", "/" };
    COMMAND_CHECK(failures, command_run_capture(root, 2, out, sizeof out) == 1,
                  "the system's own folder is not ejectable");
    const char *bare[] = { "eject" };
    COMMAND_CHECK(failures, command_run_capture(bare, 1, out, sizeof out) == 2, "usage");
    printf("eject selftest: %s\n", failures == 0 ? "passed" : "FAILED");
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
    if (err == 0)
        err = volume_eject(path);
    if (err == 0)
        command_print(&c, "%s is ejected: it is safe to remove now.\n", argv[1]);
    else
        volume_say_refusal(&c, "eject", argv[1], err);
    return command_end(&c);
}
