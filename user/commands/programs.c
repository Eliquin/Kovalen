/*
 * programs - the programs there are to run (G8d: the kernel shell's
 * `programs`, as a program): what is in /bin, the system's own (loaded
 * at boot, checked by the boot's hashes), sorted by name. Installed apps
 * are listed by 'apps'.
 */
#include "command.h"
#include "fileops/fileops.h"

static struct command c = {
    .name = "programs",
    .group = HELP_GROUP_APPS,
    .usage = "programs",
    .about = "Lists the programs in /bin (type a name to run one; 'apps' lists the\n"
             "installed apps).",
    .options = COMMAND_JSON,
};

static int selftest(void)
{
    int failures = 0;
    static char out[16384];
    const char *plain[] = { "programs" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            command_contains(out, "\n  programs\n") &&
                            command_contains(out, "\n  kosh\n"), "lists /bin");
    const char *json[] = { "programs", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0 &&
                            command_contains(out, "\"programs\":[\"") &&
                            command_contains(out, "\"ls\""), "--json");
    printf("programs selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 1)
        return command_usage(&c, "programs takes no arguments");
    struct listing l;
    int err = listing_load(&l, "/bin");
    if (err < 0) {
        command_fail(&c, "list", "/bin", err);
        return command_end(&c);
    }
    listing_sort(&l, SORT_NAME, false);
    if (c.json)
        json_array(&c, "programs");
    else
        command_print(&c, "Programs (type a name to run one):\n");
    for (size_t i = 0; i < l.count; i++) {
        if (c.json)
            json_string(&c, NULL, item_name(&l, &l.items[i]));
        else
            command_print(&c, "  %s\n", item_name(&l, &l.items[i]));
    }
    if (c.json)
        json_end_array(&c);
    listing_free(&l);
    return command_end(&c);
}
