/*
 * free_name.c - a free name at a destination: "x (2)", "x - Copy" (moved
 * out of fileops.c in TR4 step 5).
 *
 * The file explorer, the desktop and the `transfer` command name a copy
 * so that nothing waits (transfer/batch.c, tb_free_name), and apps built
 * with the SDK use the same batch library; so this one function is in
 * the musl bridge with it, apart from the rest of fileops (which isn't).
 * The contract is fileops.h's (free_destination).
 */
#include "fileops/fileops.h"

int free_destination(const char *dir, const char *name, bool is_folder, bool same_folder,
                     char *out)
{
    /* "report.txt" -> base "report", extension ".txt"; folders keep
     * their whole name as the base ("my.photos" stays one word). */
    size_t n = strlen(name);
    size_t base_length = n;
    if (!is_folder) {
        const char *ext = name_extension(name);
        if (ext[0] != '\0')
            base_length = (size_t)(ext - name) - 1;
    }
    char candidate[FILE_NAME_MAX];
    for (int attempt = 0; attempt < 1000; attempt++) {
        int number = attempt + 1;          /* 1 = no number */
        const char *copy = same_folder ? " - Copy" : "";
        size_t length;
        if (attempt == 0 && !same_folder)
            length = snprintf(candidate, sizeof candidate, "%s", name);
        else if (number == 1)
            length = snprintf(candidate, sizeof candidate, "%.*s%s%s", (int)base_length, name,
                              copy, name + base_length);
        else
            length = snprintf(candidate, sizeof candidate, "%.*s%s (%d)%s", (int)base_length,
                              name, copy, number, name + base_length);
        if (length >= sizeof candidate)
            return -ENAMETOOLONG;
        int err = path_join(dir, candidate, out);
        if (err < 0)
            return err;
        struct file_info info;
        err = file_lstat(out, &info);
        if (err == -ENOENT)
            return 0;
        if (err < 0)
            return err;
    }
    return -EEXIST;
}
