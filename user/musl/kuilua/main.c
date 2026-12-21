/*
 * main.c - kui-lua, the runner of apps written in Lua (TK6; kuilua.h says
 * what a script sees, docs/APPS-SDK.md "Apps in Lua" how one is packed).
 *
 * TWO WAYS, by the name it was started as:
 *
 *   an app's program     (the .kapp carries this runner under the app's
 *                         program name, owner's choice of 21 December
 *                         2026): it runs main.lua from its own folder and
 *                         nothing else. So the kernel sees an ordinary app
 *                         program - the app hash rule, `network = no`, the
 *                         firewall's per-app rules and agents' records
 *                         apply to it unchanged - and no one can make the
 *                         app's program run another script with the app's
 *                         identity. Arguments: only --selftest (and with
 *                         it --golden-out DIR).
 *
 *   /bin/kui-lua          the developer's: `kui-lua FILE.lua [--selftest
 *                         [--golden-out DIR]]`
 *                         runs any script, as an ordinary program of its
 *                         own (no app's identity). Only this exact path is
 *                         the developer's runner: an app whose program
 *                         were named kui-lua is still an app (make_kapp
 *                         refuses that name anyway).
 *
 * An app runs in its own folder (chdir), so a relative name in loadfile,
 * dofile or io.open means the app's own file, never one in the folder it
 * happened to be started from.
 *
 * The script is read whole (at most KUILUA_SCRIPT_MAX bytes) before it
 * runs; a script that fails to load is said on standard error, exit 2.
 * --selftest runs kuilua_selftest without a window: exit 0 when every
 * check passed, 1 otherwise; --golden-out DIR saves the pictures the
 * self-test hashes with a name (t:pixels) as DIR/NAME.bmp. Without it the app opens its window
 * (kui_run_app) and exits with its code.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kovalen.h"
#include "kuilua.h"

#define RUNNER_PATH "/bin/kui-lua"

static void usage(void)
{
    fprintf(stderr, "usage: kui-lua FILE.lua [--selftest [--golden-out DIR]]\n"
                    "       (as an app's program: [--selftest [--golden-out DIR]])\n");
}

/* The whole file, NUL-ended; NULL with errno-like *error. */
static char *read_script(const char *path, size_t *length, int *error)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        *error = -errno;
        return NULL;
    }
    char *buf = malloc(KUILUA_SCRIPT_MAX + 1);
    if (buf == NULL) {
        fclose(f);
        *error = -ENOMEM;
        return NULL;
    }
    size_t n = fread(buf, 1, KUILUA_SCRIPT_MAX + 1, f);
    bool bad = ferror(f) != 0;
    fclose(f);
    if (bad || n > KUILUA_SCRIPT_MAX) {
        free(buf);
        *error = bad ? -EIO : -E2BIG;
        return NULL;
    }
    buf[n] = '\0';
    *length = n;
    return buf;
}

int main(int argc, char **argv)
{
    /* Who am I: the kernel's path of this program. */
    struct process_details me;
    if (process_details(getpid(), &me) < 0) {
        fprintf(stderr, "kui-lua: can't read my own program's path\n");
        return 2;
    }
    me.path[sizeof me.path - 1] = '\0';
    char *slash = strrchr(me.path, '/');
    if (slash == NULL) {
        fprintf(stderr, "kui-lua: my program's path \"%s\" has no folder\n", me.path);
        return 2;
    }
    bool runner = strcmp(me.path, RUNNER_PATH) == 0;
    /* the options after the script (the runner) or from the start (an
     * app): --selftest, and with it --golden-out DIR */
    int first = runner ? 2 : 1;
    if (runner && argc < 2) {
        usage();
        return 2;
    }
    bool selftest = false;
    const char *golden_out = NULL;
    for (int i = first; i < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0 && !selftest) {
            selftest = true;
        } else if (strcmp(argv[i], "--golden-out") == 0 && golden_out == NULL && i + 1 < argc) {
            golden_out = argv[++i];
        } else {
            usage();
            return 2;
        }
    }
    if (golden_out != NULL && !selftest) {
        fprintf(stderr, "kui-lua: --golden-out goes with --selftest\n");
        return 2;
    }
    char folder[sizeof me.path + 16], script[sizeof me.path + 16];
    if (runner) {
        if (strlen(argv[1]) >= sizeof script) {
            fprintf(stderr, "kui-lua: the script's path is too long\n");
            return 2;
        }
        snprintf(script, sizeof script, "%s", argv[1]);
        snprintf(folder, sizeof folder, "%s", script);
        char *s = strrchr(folder, '/');
        if (s != NULL)
            *s = '\0';
        else
            snprintf(folder, sizeof folder, ".");
    } else {
        /* an app: its own main.lua, nothing else */
        *slash = '\0';
        snprintf(folder, sizeof folder, "%s", me.path);
        snprintf(script, sizeof script, "%s/main.lua", me.path);
        if (chdir(folder) != 0) {
            fprintf(stderr, "kui-lua: can't enter the app's folder %s: %s\n", folder,
                    strerror(errno));
            return 2;
        }
    }
    size_t length = 0;
    int error = 0;
    char *source = read_script(script, &length, &error);
    if (source == NULL) {
        fprintf(stderr, "kui-lua: can't read %s: %s\n", script,
                error == -E2BIG ? "over 1 MiB" : strerror(-error));
        return 2;
    }
    const char *chunk = strrchr(script, '/') != NULL ? strrchr(script, '/') + 1 : script;
    struct kuilua_options o = { .size = sizeof o, .source = source, .length = length,
                                .chunk = chunk, .folder = folder };
    kuilua *k = NULL;
    char why[512];
    int r = kuilua_load(&o, &k, why, sizeof why);
    free(source);
    if (r != 0) {
        fprintf(stderr, "kui-lua: %s: %s\n", script, why);
        return 2;
    }
    if (selftest) {
        int failed = kuilua_selftest(k, kui_system_theme(false), golden_out);
        kuilua_free(k);
        return failed == 0 ? 0 : 1;
    }
    struct kui_app_def def;
    kuilua_app_def(k, &def);
    r = kui_run_app(&def);
    kuilua_free(k);
    if (r < 0) {
        fprintf(stderr, "kui-lua: the window couldn't open (%d)\n", r);
        return 1;
    }
    return r;
}
