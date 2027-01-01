/*
 * df - the mounted volumes and their free space (G8d stage 4: the kernel
 * shell's `df`, as a program; VOLUME_MOUNTS and SYS_FS_INFO).
 *
 *   df          every mounted file system: where, its type, size, used,
 *               free, device and label; then the bind mounts
 *
 * Open to everyone: mount points, sizes and labels are not private.
 */
#include "command.h"

#define MOUNTS_MAX 64

static struct command c = {
    .name = "df",
    .group = HELP_GROUP_STORAGE,
    .usage = "df",
    .about = "Shows the mounted volumes: where, their type, size, used and free space, "
             "device and label.",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    char out[8192];
    const char *plain[] = { "df" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "Mounted on") &&
                            command_contains(out, "/tmp"),
                  "the table");
    const char *json[] = { "df", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_json_whole(out) &&
                            command_contains(out, "\"path\":\"/\"") &&
                            command_contains(out, "\"used_bytes\":") &&
                            command_contains(out, "\"free_bytes\":"),
                  "as JSON");
    const char *extra[] = { "df", "/tmp" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == 2, "usage");
    printf("df selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc != 1)
        return command_usage(&c, "df takes no arguments");
    static struct volume_mount mounts[MOUNTS_MAX];
    long n = volume_mounts(mounts, MOUNTS_MAX);
    if (n < 0) {
        command_error(&c, (int)n, "can't list the mounts");
        return command_end(&c);
    }
    long shown = n < MOUNTS_MAX ? n : MOUNTS_MAX;
    if (c.json)
        json_array(&c, "mounts");
    else
        command_print(&c, "  %-12s %-7s %10s %10s %10s  %-9s %s\n", "Mounted on", "Type", "Size",
                      "Used", "Free", "Device", "Label");
    for (long i = 0; i < shown; i++) {
        const struct volume_mount *m = &mounts[i];
        if (m->flags & VOLUME_MOUNT_BIND) {
            if (c.json) {
                json_object(&c, NULL);
                json_string(&c, "path", m->path);
                json_bool(&c, "bind", true);
                json_string(&c, "shows", m->shows);
                json_end_object(&c);
            } else {
                command_print(&c, "  %-12s shows %s\n", m->path, m->shows);
            }
            continue;
        }
        struct fs_info info;
        if (fs_info(m->path, &info) < 0)
            continue;                   /* unmounted meanwhile, or not ours to see */
        if (c.json) {
            json_object(&c, NULL);
            json_string(&c, "path", m->path);
            json_bool(&c, "bind", false);
            json_string(&c, "type", info.type);
            json_uint(&c, "total_bytes", info.total_bytes);
            /* As the table's Used: never below 0 if free > total. */
            json_uint(&c, "used_bytes", info.total_bytes - (info.free_bytes < info.total_bytes
                                                                ? info.free_bytes
                                                                : info.total_bytes));
            json_uint(&c, "free_bytes", info.free_bytes);
            json_string(&c, "device", m->device);
            json_string(&c, "label", info.label);
            json_bool(&c, "read_only", info.read_only != 0);
            json_end_object(&c);
            continue;
        }
        char size[16], used[16], free_text[16];
        command_size_text(info.total_bytes, size, sizeof size);
        command_size_text(info.total_bytes - (info.free_bytes < info.total_bytes
                                                  ? info.free_bytes : info.total_bytes),
                          used, sizeof used);
        command_size_text(info.free_bytes, free_text, sizeof free_text);
        command_print(&c, "  %-12s %-7s %10s %10s %10s  %-9s %s%s\n", m->path, info.type, size,
                      used, free_text, m->device[0] ? m->device : "-", info.label,
                      info.read_only ? " (read-only)" : "");
    }
    if (c.json) {
        json_end_array(&c);
        json_bool(&c, "cut", n > MOUNTS_MAX);
    } else if (n > MOUNTS_MAX) {
        command_print(&c, "  ... and %ld more\n", n - MOUNTS_MAX);
    }
    return command_end(&c);
}
