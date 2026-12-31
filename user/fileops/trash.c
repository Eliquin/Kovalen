/*
 * trash.c - the Trash: deleting that can be undone.
 *
 * "Move to Trash" doesn't delete anything: it moves the file (or the
 * folder, with everything in it) into a folder of your home, and writes
 * down where it came from, so "Restore" can put it back. Only "Empty
 * Trash", or deleting from inside the Trash, or Shift+Delete, removes
 * things for good.
 *
 * THE LAYOUT, the one Linux desktops share (freedesktop.org's "Trash
 * specification"), so it is easy to look at with the Terminal:
 *
 *   ~/.Trash/files/notes.txt              the file itself
 *   ~/.Trash/info/notes.txt.trashinfo     where it came from:
 *       [Trash Info]
 *       Path=/home/alice/projects/notes.txt
 *       DeletionDate=2026-12-04T10:15:00
 *
 * Two files called notes.txt from two folders become "notes.txt" and
 * "notes (2).txt" in the Trash; each has its own .trashinfo, so each
 * goes back to its own folder - under its own name, or as "notes (2).txt"
 * if a new notes.txt was made there meanwhile. If the folder it came
 * from is gone, it is made again.
 *
 * One trash per person, in the home. Moving something there from
 * another volume (a USB drive, /tmp in memory) copies it and then deletes
 * the original - move_tree() does that, and keeps the original if the
 * copy failed. A read-only volume can't give anything to the Trash (it
 * can't delete either).
 *
 * Every function takes the trash folder, so `files --selftest` can try
 * all of this in /tmp without touching anybody's real Trash. Nothing
 * here draws.
 *
 * The home folder and its Desktop are found here too: the Trash, the
 * Desktop and Files' "Home" are all /home/NAME, NAME being the account
 * the program runs as (identity()).
 */
#include "fileops/fileops.h"
#include "lib/time.h"

#define INFO_SUFFIX ".trashinfo"

int home_folder(char *out)
{
    struct account_entry me;
    if (identity(&me) < 0)
        return -ENOENT;
    char home[FILE_PATH_MAX];
    if (snprintf(home, sizeof home, "/home/%s", me.name) >= (int)sizeof home)
        return -ENAMETOOLONG;
    struct file_info info;
    if (file_stat(home, &info) < 0 || info.type != FILE_TYPE_DIR)
        return -ENOENT;
    strlcpy(out, home, FILE_PATH_MAX);
    return 0;
}

int desktop_folder(char *out, bool create)
{
    char home[FILE_PATH_MAX], path[FILE_PATH_MAX];
    int err = home_folder(home);
    if (err == 0)
        err = path_join(home, DESKTOP_FOLDER_NAME, path);
    if (err < 0)
        return err;
    struct file_info info;
    err = file_stat(path, &info);
    if (err == -ENOENT && create) {
        /* The first desktop of a new account: make it, as Windows does. */
        err = dir_create(path);
        if (err == -EEXIST)
            err = 0;            /* made by another program meanwhile */
        if (err == 0)
            err = file_stat(path, &info);
    }
    if (err < 0)
        return err;
    if (info.type != FILE_TYPE_DIR)
        return -ENOTDIR;
    strlcpy(out, path, FILE_PATH_MAX);
    return 0;
}

int trash_folder(char *out)
{
    char home[FILE_PATH_MAX];
    int err = home_folder(home);
    return err < 0 ? err : path_join(home, ".Trash", out);
}

/* trash + "/files" or "/info" (+ "/" + name [+ suffix]). */
static int part(const char *trash, const char *which, const char *name, const char *suffix,
                char *out)
{
    char dir[FILE_PATH_MAX];
    int err = path_join(trash, which, dir);
    if (err < 0 || name == NULL) {
        if (err == 0)
            strlcpy(out, dir, FILE_PATH_MAX);
        return err;
    }
    char full_name[FILE_NAME_MAX];
    if (snprintf(full_name, sizeof full_name, "%s%s", name, suffix != NULL ? suffix : "") >=
        (int)sizeof full_name)
        return -ENAMETOOLONG;
    return path_join(dir, full_name, out);
}

int trash_files_folder(const char *trash, char *out)
{
    return part(trash, "files", NULL, NULL, out);
}

static int make_folder(const char *path)
{
    int err = dir_create(path);
    return err == -EEXIST ? 0 : err;
}

int trash_prepare(const char *trash)
{
    char path[FILE_PATH_MAX];
    int err = make_folder(trash);
    if (err == 0)
        err = part(trash, "files", NULL, NULL, path);
    if (err == 0)
        err = make_folder(path);
    if (err == 0)
        err = part(trash, "info", NULL, NULL, path);
    if (err == 0)
        err = make_folder(path);
    return err;
}

const char *trash_put_problem(const char *trash, const char *path, char *buffer, size_t size)
{
    if (path_is_within(trash, path))
        snprintf(buffer, size, "%s is the Trash itself, or holds it.", path);
    else if (path_is_within(path, trash))
        snprintf(buffer, size, "%s is in the Trash already.", path);
    else
        return NULL;
    return buffer;
}

int trash_put(const char *trash, const char *path, char *trashed_name, size_t name_size,
              struct op_report *r, struct op_context *ctx)
{
    return trash_put_as(trash, path, path, trashed_name, name_size, r, ctx);
}

int trash_put_as(const char *trash, const char *path, const char *as, char *trashed_name,
                 size_t name_size, struct op_report *r, struct op_context *ctx)
{
    char files[FILE_PATH_MAX], target[FILE_PATH_MAX], info_path[FILE_PATH_MAX];
    int err = trash_prepare(trash);
    if (err < 0) {
        report_failure(r, "make the Trash folder", trash, err);
        return err;
    }
    char line[REPORT_LINE_MAX];
    if (trash_put_problem(trash, path, line, sizeof line) != NULL) {
        r->failures++;
        report_note(r, line);
        return -EINVAL;
    }
    struct file_info info;
    err = file_lstat(path, &info);
    if (err < 0) {
        report_failure(r, "find", path, err);
        return err;
    }
    part(trash, "files", NULL, NULL, files);
    /* A free name in files/ whose info/ name is free too (a stale
     * .trashinfo without its file is just removed). */
    for (int attempt = 0; attempt < 2; attempt++) {
        err = free_destination(files, path_name(as), info.type == FILE_TYPE_DIR, false,
                               target);
        if (err < 0) {
            report_failure(r, "find a name in the Trash for", path, err);
            return err;
        }
        err = part(trash, "info", path_name(target), INFO_SUFFIX, info_path);
        if (err < 0) {
            report_failure(r, "move to the Trash", path, err);
            return err;
        }
        struct file_info stale;
        if (file_stat(info_path, &stale) < 0)
            break;
        file_delete(info_path);
    }

    /* The note first, whole and durable: if writing it fails, nothing
     * has moved yet. */
    err = trash_note(trash, path_name(target), as);
    if (err < 0) {
        file_delete(info_path);
        report_failure(r, "write where it came from, for", path, err);
        return err;
    }
    err = move_tree(path, target, r, ctx);
    if (err < 0) {
        /* Not (completely) moved: the original is still where it was. If
         * a partial copy is in the Trash, it can stay there - its note
         * says where it belongs - but a note without anything to restore
         * would only confuse. */
        if (file_lstat(target, &info) < 0)
            file_delete(info_path);
        return err;
    }
    if (trashed_name != NULL)
        strlcpy(trashed_name, path_name(target), name_size);
    return 0;
}

int trash_origin(const char *trash, const char *name, char *out)
{
    char info_path[FILE_PATH_MAX];
    int err = part(trash, "info", name, INFO_SUFFIX, info_path);
    if (err < 0)
        return err;
    int h = file_open(info_path, FILE_READ);
    if (h < 0)
        return h;
    char text[FILE_PATH_MAX + 128];
    long n = file_read(h, text, sizeof text - 1);
    handle_close(h);
    if (n < 0)
        return (int)n;
    text[n] = '\0';
    /* The "Path=" line. */
    for (char *line = text; line != NULL && *line != '\0';) {
        char *end = strchr(line, '\n');
        if (end != NULL)
            *end = '\0';
        if (strncmp(line, "Path=", 5) == 0) {
            char resolved[FILE_PATH_MAX];
            if (line[5] != '/' || path_resolve("/", line + 5, resolved) < 0)
                return -EINVAL;
            strlcpy(out, resolved, FILE_PATH_MAX);
            return 0;
        }
        line = end != NULL ? end + 1 : NULL;
    }
    return -EINVAL;
}

/* Make folder `path` and every missing folder above it. */
static int make_folders(const char *path)
{
    struct file_info info;
    if (file_stat(path, &info) == 0)
        return info.type == FILE_TYPE_DIR ? 0 : -ENOTDIR;
    if (path_is_root(path))
        return -ENOENT;
    char parent[FILE_PATH_MAX];
    path_parent(path, parent);
    int err = make_folders(parent);
    return err < 0 ? err : make_folder(path);
}

int trash_restore(const char *trash, const char *name, char *restored,
                  struct op_report *r, struct op_context *ctx)
{
    char from[FILE_PATH_MAX], origin[FILE_PATH_MAX], info_path[FILE_PATH_MAX];
    int err = part(trash, "files", name, NULL, from);
    if (err == 0)
        err = part(trash, "info", name, INFO_SUFFIX, info_path);
    if (err < 0) {
        report_failure(r, "restore", name, err);
        return err;
    }
    err = trash_origin(trash, name, origin);
    if (err < 0) {
        char line[REPORT_LINE_MAX];
        snprintf(line, sizeof line, "Nobody knows where %s came from (its note in the Trash "
                 "is missing): drag it out by hand - Cut, then Paste.", name);
        r->failures++;
        report_note(r, line);
        return -ENOENT;
    }
    struct file_info info;
    err = file_lstat(from, &info);
    if (err < 0) {
        report_failure(r, "find", from, err);
        return err;
    }
    char folder[FILE_PATH_MAX], target[FILE_PATH_MAX];
    path_parent(origin, folder);
    err = make_folders(folder);
    if (err < 0) {
        report_failure(r, "make the folder again:", folder, err);
        return err;
    }
    err = free_destination(folder, path_name(origin), info.type == FILE_TYPE_DIR, false, target);
    if (err < 0) {
        report_failure(r, "find a free name in", folder, err);
        return err;
    }
    err = move_tree(from, target, r, ctx);
    if (err < 0)
        return err;
    file_delete(info_path);
    if (restored != NULL)
        strlcpy(restored, target, FILE_PATH_MAX);
    return 0;
}

int trash_erase(const char *trash, const char *name, struct op_report *r,
                struct op_context *ctx)
{
    char path[FILE_PATH_MAX], info_path[FILE_PATH_MAX];
    int err = part(trash, "files", name, NULL, path);
    if (err == 0)
        err = part(trash, "info", name, INFO_SUFFIX, info_path);
    if (err < 0) {
        report_failure(r, "delete", name, err);
        return err;
    }
    err = delete_tree(path, r, ctx);
    struct file_info info;
    if (file_lstat(path, &info) < 0)
        file_delete(info_path);         /* gone: its note goes too */
    return err;
}

/* Remove every note whose file is gone (a crash half-way, an earlier
 * failure, a Restore that made its way). Best effort: 0, or why the
 * notes couldn't be listed. */
int trash_tidy(const char *trash)
{
    char files[FILE_PATH_MAX], infos[FILE_PATH_MAX];
    int err = part(trash, "files", NULL, NULL, files);
    if (err == 0)
        err = part(trash, "info", NULL, NULL, infos);
    if (err < 0)
        return err;
    struct listing l;
    err = listing_load(&l, infos);
    if (err < 0)
        return err;
    for (size_t i = 0; i < l.count; i++) {
        char path[FILE_PATH_MAX], name[FILE_NAME_MAX], target[FILE_PATH_MAX];
        const char *info_name = item_name(&l, &l.items[i]);
        size_t n = strlen(info_name), suffix = strlen(INFO_SUFFIX);
        if (n <= suffix || strcmp(info_name + n - suffix, INFO_SUFFIX) != 0)
            continue;
        snprintf(name, sizeof name, "%.*s", (int)(n - suffix), info_name);
        struct file_info info;
        if (path_join(files, name, target) == 0 && file_lstat(target, &info) < 0 &&
            path_join(infos, info_name, path) == 0)
            file_delete(path);
    }
    listing_free(&l);
    return 0;
}

/* Write `name`'s note: where it came from and when, whole and durable
 * (a temporary file, synced, put in place over a stale one). A path with
 * a newline in it can't be written in the note's format: -EINVAL. */
int trash_note(const char *trash, const char *name, const char *origin)
{
    if (strchr(origin, '\n') != NULL || origin[0] != '/' || strchr(name, '/') != NULL ||
        strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || name[0] == '\0')
        return -EINVAL;
    int err = trash_prepare(trash);
    char info_path[FILE_PATH_MAX];
    if (err == 0)
        err = part(trash, "info", name, INFO_SUFFIX, info_path);
    if (err < 0)
        return err;
    int64_t now = 0;
    unix_time(&now);
    struct date_time dt;
    time_from_unix(now, &dt);
    char text[FILE_PATH_MAX + 96];
    int n = snprintf(text, sizeof text,
                     "[Trash Info]\nPath=%s\nDeletionDate=%d-%02u-%02uT%02u:%02u:%02u\n", origin,
                     (int)dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
    if (n < 0 || (size_t)n >= sizeof text)
        return -ENAMETOOLONG;
    return file_save_atomic(info_path, text, (size_t)n);
}

/* Remove `name`'s note (0 if it had none). */
int trash_unnote(const char *trash, const char *name)
{
    if (strchr(name, '/') != NULL || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
        name[0] == '\0')
        return -EINVAL;
    char info_path[FILE_PATH_MAX];
    int err = part(trash, "info", name, INFO_SUFFIX, info_path);
    if (err < 0)
        return err;
    err = file_delete(info_path);
    return err == -ENOENT ? 0 : err;
}

int trash_empty(const char *trash, struct op_report *r, struct op_context *ctx)
{
    char files[FILE_PATH_MAX];
    part(trash, "files", NULL, NULL, files);
    struct listing l;
    int first_error = 0;
    if (listing_load(&l, files) == 0) {
        for (size_t i = 0; i < l.count && !r->cancelled; i++) {
            int err = trash_erase(trash, item_name(&l, &l.items[i]), r, ctx);
            if (err < 0 && first_error == 0)
                first_error = err;
        }
        listing_free(&l);
    }
    /* Notes whose files are gone (a crash half-way, an earlier failure). */
    if (!r->cancelled)
        trash_tidy(trash);
    return first_error;
}

bool trash_has_items(const char *trash)
{
    char files[FILE_PATH_MAX];
    if (part(trash, "files", NULL, NULL, files) < 0)
        return false;
    int dir = file_open(files, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return false;
    struct file_entry entry;
    bool any = dir_read(dir, &entry) == 1;
    handle_close(dir);
    return any;
}

size_t trash_count(const char *trash)
{
    char files[FILE_PATH_MAX];
    if (part(trash, "files", NULL, NULL, files) < 0)
        return 0;
    int dir = file_open(files, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return 0;
    struct file_entry entry;
    size_t n = 0;
    while (dir_read(dir, &entry) == 1)
        n++;
    handle_close(dir);
    return n;
}

/* ------------------------------------------------- auto-delete (sweep) -- */

/* Two digits at `p` into *out; false if either isn't a digit. */
static bool two_digits(const char *p, unsigned *out)
{
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9')
        return false;
    *out = (unsigned)(p[0] - '0') * 10u + (unsigned)(p[1] - '0');
    return true;
}

bool trash_note_date(const char *text, size_t size, int64_t *when)
{
    static const char key[] = "DeletionDate=";
    const size_t key_len = sizeof key - 1;
    for (size_t at = 0; at < size;) {
        const char *line = text + at;
        const char *nl = memchr(line, '\n', size - at);
        size_t len = nl != NULL ? (size_t)(nl - line) : size - at;
        at += len + 1;
        if (len < key_len || memcmp(line, key, key_len) != 0)
            continue;
        /* Exactly YYYY-MM-DDTHH:MM:SS (what trash_note writes; another
         * program's note with a zone or fractions is not guessed at). */
        const char *v = line + key_len;
        if (len - key_len != 19 || v[4] != '-' || v[7] != '-' || v[10] != 'T' ||
            v[13] != ':' || v[16] != ':')
            return false;
        unsigned hi, lo, mo, d, h, mi, sec;
        if (!two_digits(v, &hi) || !two_digits(v + 2, &lo) || !two_digits(v + 5, &mo) ||
            !two_digits(v + 8, &d) || !two_digits(v + 11, &h) || !two_digits(v + 14, &mi) ||
            !two_digits(v + 17, &sec))
            return false;
        struct date_time dt = { .year = (int32_t)(hi * 100u + lo), .month = (uint8_t)mo,
                                .day = (uint8_t)d, .hour = (uint8_t)h, .minute = (uint8_t)mi,
                                .second = (uint8_t)sec };
        /* Before 2020 means the clock wasn't known when it was trashed
         * (trash_note writes 1970 then): its age is unknown, so it is
         * never auto-deleted. */
        if (!time_is_valid(&dt) || dt.year < 2020)
            return false;
        *when = time_to_unix(&dt);
        return true;
    }
    return false;
}

/* One entry of info/: the item's name (without INFO_SUFFIX) in name[],
 * and its note's date in *when. false for anything else: not a note, a
 * name that can't be an item's, a note that can't be read, is bigger than
 * any trash_note writes (not ours: left alone) or has no date we read. */
static bool note_read(const char *info, const char *entry, char name[FILE_NAME_MAX],
                      int64_t *when)
{
    const size_t suffix = sizeof INFO_SUFFIX - 1;
    size_t n = strlen(entry);
    if (n <= suffix || strcmp(entry + n - suffix, INFO_SUFFIX) != 0 ||
        n - suffix >= FILE_NAME_MAX)
        return false;
    memcpy(name, entry, n - suffix);
    name[n - suffix] = '\0';
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strchr(name, '/') != NULL)
        return false;
    char path[FILE_PATH_MAX];
    if (path_join(info, entry, path) < 0)
        return false;
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    char text[FILE_PATH_MAX + 128];
    long got = file_read(h, text, sizeof text);
    handle_close(h);
    return got > 0 && (size_t)got < sizeof text && trash_note_date(text, (size_t)got, when);
}

int trash_expired(const char *trash, int64_t now, uint32_t age, uint32_t *from,
                  uint32_t notes_max, bool (*found)(void *arg, const char *name), void *arg)
{
    if (trash == NULL || found == NULL || from == NULL || age == 0 || now <= 0 ||
        notes_max == 0)
        return -EINVAL;
    char info[FILE_PATH_MAX];
    int err = part(trash, "info", NULL, NULL, info);
    if (err < 0)
        return err;
    int dir = file_open(info, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return dir;
    struct file_entry entry;
    uint32_t scanned = 0, skipped = 0;
    int matched = 0;
    long r = 1;
    /* Where the last look stopped (fresh review: every look started at
     * the top, so notes that never expire could use up the budget and
     * keep the old items after them from ever being reached). Skipping
     * reads names only, no note. */
    while (skipped < *from && (r = dir_read(dir, &entry)) == 1)
        skipped++;
    bool stopped = false;
    while (r == 1 && scanned < notes_max && (r = dir_read(dir, &entry)) == 1) {
        scanned++;
        /* The note, bounded: a note bigger than any trash_note writes is
         * not one of ours and is left alone (note_read). */
        char name[FILE_NAME_MAX];
        int64_t when;
        if (!note_read(info, entry.name, name, &when))
            continue;
        /* A date ahead of the clock (the clock was set back): not yet. */
        if (when > now || now - when < (int64_t)age)
            continue;
        /* Only items that are there: an orphan note is trash_tidy's. */
        char item[FILE_PATH_MAX];
        struct file_info fi;
        if (part(trash, "files", name, NULL, item) < 0 || file_stat(item, &fi) < 0)
            continue;
        matched++;
        if (!found(arg, name)) {
            stopped = true;
            break;
        }
    }
    handle_close(dir);
    if (r < 0)
        return (int)r;
    /* The end of the folder: the next look starts at the top again. Else
     * after what was read - less the items found, whose notes go with
     * them, so what followed moves up. (Names that move about between
     * looks are met again at the next round: nothing is missed for good.) */
    if (r == 0 && !stopped)
        *from = 0;
    else
        *from = skipped + scanned - (uint32_t)matched;
    return matched;
}

/* ------------------------------------------- the Trash's limits (K895) -- */

int trash_oldest(const char *trash, int64_t now, struct trash_aged *out, uint32_t max,
                 uint32_t notes_max, bool *partial)
{
    if (trash == NULL || out == NULL || max == 0 || notes_max == 0 || now <= 0 ||
        partial == NULL)
        return -EINVAL;
    *partial = false;
    char info[FILE_PATH_MAX];
    int err = part(trash, "info", NULL, NULL, info);
    if (err < 0)
        return err;
    int dir = file_open(info, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return dir;
    struct file_entry entry;
    uint32_t scanned = 0, count = 0;
    long r;
    while ((r = dir_read(dir, &entry)) == 1) {
        if (scanned++ >= notes_max) {
            *partial = true;            /* more notes than a look reads */
            break;
        }
        char name[FILE_NAME_MAX];
        int64_t when;
        /* A date ahead of the clock: its age is not known, never taken. */
        if (!note_read(info, entry.name, name, &when) || when > now)
            continue;
        /* Kept sorted, oldest first (ties by name, so the order is the
         * same whatever order the folder lists them in): the place of
         * this one, and nothing to do when the list is full of older. */
        uint32_t at = count;
        while (at > 0 && (out[at - 1].when > when ||
                          (out[at - 1].when == when && strcmp(out[at - 1].name, name) > 0)))
            at--;
        if (at >= max)
            continue;
        /* Only items that are there: an orphan note is trash_tidy's. */
        char item[FILE_PATH_MAX];
        struct file_info fi;
        if (part(trash, "files", name, NULL, item) < 0 || file_stat(item, &fi) < 0)
            continue;
        uint32_t last = count < max ? count : max - 1;
        memmove(&out[at + 1], &out[at], (last - at) * sizeof *out);
        out[at].when = when;
        strlcpy(out[at].name, name, sizeof out[at].name);
        if (count < max)
            count++;
    }
    handle_close(dir);
    if (r < 0)
        return (int)r;
    return (int)count;
}

#define TREE_DEPTH 24                   /* folders open at once (as Settings' walk) */

int trash_tree_bytes(const char *path, uint32_t *budget, uint64_t *bytes, bool *partial)
{
    if (path == NULL || budget == NULL || bytes == NULL || partial == NULL)
        return -EINVAL;
    struct file_info fi;
    int err = file_lstat(path, &fi);
    if (err < 0)
        return err;
    if (fi.type != FILE_TYPE_DIR) {
        *bytes += fi.size;              /* a file, or a link's own size */
        return 0;
    }
    /* Folders: depth first with the open folders on a stack; a link is
     * never followed (dir_read gives its own type, only folders open).
     * Each folder is opened BENEATH its parent's handle, by its one name,
     * without following a link (audit 16, r3 L13): a link swapped in for
     * a folder after dir_read said "folder" is refused (-ELOOP), so the
     * walk never counts another tree, which would skew the limit. */
    int stack[TREE_DEPTH];
    int depth = 0;
    int dir = file_open(path, FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
    if (dir < 0)
        return dir;
    stack[0] = dir;
    depth = 1;
    while (depth > 0) {
        if (*budget == 0) {
            *partial = true;
            break;
        }
        struct file_entry e;
        int top = depth - 1;
        long r = dir_read(stack[top], &e);
        if (r != 1) {
            if (r < 0)
                *partial = true;        /* a folder that can't be read */
            handle_close(stack[top]);
            depth--;
            continue;
        }
        (*budget)--;
        e.name[FILE_NAME_MAX - 1] = '\0';
        if (e.type != FILE_TYPE_DIR) {
            *bytes += e.size;
            continue;
        }
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
            continue;
        if (depth >= TREE_DEPTH) {
            *partial = true;
            continue;
        }
        int d = file_open_beneath(stack[top], e.name,
                                  FILE_READ | FILE_DIRECTORY | FILE_NOFOLLOW);
        if (d < 0) {
            *partial = true;
            continue;
        }
        stack[depth++] = d;
    }
    while (depth > 0)
        handle_close(stack[--depth]);
    return 0;
}
