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
    size_t tail = n - base_length;          /* ".txt", or 0 */
    for (int attempt = 0; attempt < 1000; attempt++) {
        int number = attempt + 1;          /* 1 = no number */
        const char *copy = same_folder ? " - Copy" : "";
        if (attempt == 0 && !same_folder) {
            if (n >= sizeof candidate)
                return -ENAMETOOLONG;
            memcpy(candidate, name, n + 1);
        } else {
            char suffix[32];
            if (number == 1)
                snprintf(suffix, sizeof suffix, "%s", copy);
            else
                snprintf(suffix, sizeof suffix, "%s (%d)", copy, number);
            /* A name too long for the words: its base is shortened to fit
             * (audit 16, r3 L14: a 250-byte name couldn't be duplicated),
             * never inside a UTF-8 character; the extension is kept. */
            /* Room: one name's, and what the whole path leaves after
             * "dir/" (FILE_PATH_MAX counts the whole path). */
            size_t room = sizeof candidate - 1;
            size_t d = strlen(dir);
            size_t lead = (d == 1 && dir[0] == '/') ? 1 : d + 1;
            if (lead >= FILE_PATH_MAX - 1)
                return -ENAMETOOLONG;
            if (room > FILE_PATH_MAX - 1 - lead)
                room = FILE_PATH_MAX - 1 - lead;
            size_t fixed = strlen(suffix) + tail;
            if (fixed >= room)
                return -ENAMETOOLONG;
            size_t keep = base_length;
            if (keep > room - fixed) {
                keep = room - fixed;
                while (keep > 0 && ((unsigned char)name[keep] & 0xC0) == 0x80)
                    keep--;
            }
            if (keep == 0)
                return -ENAMETOOLONG;
            snprintf(candidate, sizeof candidate, "%.*s%s%s", (int)keep, name, suffix,
                     name + base_length);
        }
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
