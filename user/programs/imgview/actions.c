/*
 * actions.c - what the menus do with the shown picture.
 *
 *   Copy                 the picture (as turned on screen) onto the
 *                        clipboard as a BMP, for Paint's Paste. The
 *                        clipboard holds at most 4 MB per format, so a
 *                        big photo is copied at the largest size that
 *                        fits, and the message says so.
 *   Set as background    a copy just big enough to cover the screen is
 *                        written as a BMP into ~/Pictures and the
 *                        desktop's wallpaper setting points at it (the
 *                        desktop then loads a small BMP, not a 12 MB
 *                        JPEG). Two names take turns, because the
 *                        desktop reloads when the setting's path changes.
 *   Delete               to the Trash of Files (~/.Trash, with a note of
 *                        where it came from, so Files can restore it);
 *                        when there is no Trash (no home folder), for
 *                        good. Clear sentences for a read-only file, a
 *                        read-only drive and missing permission.
 *   Save rotation        a BMP is rewritten turned (safely: a temporary
 *                        file, then renamed); any other format is saved
 *                        as a new BMP next to it - Kovalen writes BMP only.
 *   Open with Paint, Open file location, Properties: other programs,
 *                        started as our children (collected when done).
 */
#include "photos.h"
#include "lib/time.h"

#define MAX_CHILDREN 8

static int64_t children[MAX_CHILDREN];
static int child_count;

void format_bytes(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024)
        snprintf(out, size, "%lu bytes", (unsigned long)bytes);
    else if (bytes < 1024 * 1024)
        snprintf(out, size, "%lu.%lu KB", (unsigned long)(bytes / 1024),
                 (unsigned long)(bytes % 1024 * 10 / 1024));
    else
        snprintf(out, size, "%lu.%lu MB", (unsigned long)(bytes >> 20),
                 (unsigned long)((bytes & 0xFFFFF) * 10 >> 20));
}

static const char *file_error_text(int err)
{
    switch (err) {
    case -ENOENT:  return "it no longer exists (moved or deleted?)";
    case -EACCES:
    case -EPERM:   return "you don't have permission to open it";
    case -EISDIR:  return "it is a folder";
    case -EFBIG:   return "the file is too big (over 256 MB)";
    case -ENOMEM:  return "there is not enough memory";
    case -EIO:     return "the drive could not be read";
    default:       return error_name(err);
    }
}

bool loader_status_crashed(int32_t status);

void describe_failure(const char *name, int32_t status, uint32_t format, char *out, size_t size)
{
    const char *kind = format != GFX_FORMAT_UNKNOWN ? gfx_image_format_name(format) : NULL;
    if (STATUS_IS_FILE(status)) {
        snprintf(out, size, "%s can't be opened: %s.", name,
                 file_error_text(STATUS_ERRNO(status)));
        return;
    }
    if (loader_status_crashed(status)) {
        snprintf(out, size, "%s can't be shown: reading it made the decoder stop. "
                 "The file is probably damaged.", name);
        return;
    }
    switch (status) {
    case GFX_IMAGE_UNKNOWN:
        snprintf(out, size, "%s isn't a picture Photos can read. Photos opens BMP, PNG, JPEG "
                 "and GIF files.", name);
        return;
    case GFX_IMAGE_TOO_LARGE:
        snprintf(out, size, "%s is too large to show: Photos opens pictures of up to %d "
                 "pixels a side and %d megapixels.", name, GFX_IMAGE_MAX_SIDE,
                 (int)(GFX_IMAGE_MAX_PIXELS / 1000000));
        return;
    case GFX_IMAGE_NO_MEMORY:
        snprintf(out, size, "There isn't enough free memory to show %s. Close some programs "
                 "and try again.", name);
        return;
    case GFX_IMAGE_UNSUPPORTED:
        snprintf(out, size, "%s uses a kind of %s Photos can't read yet.", name,
                 kind != NULL ? kind : "picture");
        return;
    case GFX_IMAGE_TRUNCATED:
        snprintf(out, size, "%s can't be shown: the file is cut off (perhaps not completely "
                 "copied or downloaded).", name);
        return;
    default:
        snprintf(out, size, "%s can't be shown: the %s file is damaged (%s).", name,
                 kind != NULL ? kind : "picture", gfx_image_error_name(status));
        return;
    }
}

/* ------------------------------------------------------- turned copies -- */

int picture_turned_copy(const struct picture *p, int l, struct turn t, struct gfx_surface *out)
{
    const struct level *lv = &p->level[l];
    int32_t W = lv->width, H = lv->height;
    bool swap = t.quarter & 1;
    int err = gfx_surface_alloc(out, swap ? H : W, swap ? W : H);
    if (err < 0)
        return err;
    for (int32_t v = 0; v < out->height; v++) {
        uint32_t *row = out->pixels + (size_t)v * out->stride;
        for (int32_t u = 0; u < out->width; u++) {
            int32_t x, y;
            switch (t.quarter & 3) {
            case 0:  x = u;         y = v;         break;
            case 1:  x = v;         y = H - 1 - u; break;
            case 2:  x = W - 1 - u; y = H - 1 - v; break;
            default: x = W - 1 - v; y = u;         break;
            }
            if (t.mirror)
                x = W - 1 - x;
            row[u] = lv->rows[y][x];
        }
    }
    return 0;
}

/* The smallest level at least w x h (or level 0). */
static int level_at_least(const struct picture *p, int64_t w, int64_t h)
{
    int l = 0;
    while (l + 1 < p->level_count && p->level[l + 1].width >= w && p->level[l + 1].height >= h)
        l++;
    return l;
}

/* ------------------------------------------------------------- copy -- */

bool action_copy_image(const struct picture *p, struct turn t, char *message, size_t size)
{
    bool alpha = p->has_alpha;
    /* The biggest level whose BMP fits the clipboard. */
    int l = 0;
    while (l + 1 < p->level_count &&
           gfx_bmp_encoded_size(p->level[l].width, p->level[l].height, alpha) >
               CLIPBOARD_ITEM_MAX)
        l++;
    size_t bytes = gfx_bmp_encoded_size(p->level[l].width, p->level[l].height, alpha);
    if (bytes == 0 || bytes > CLIPBOARD_ITEM_MAX) {
        snprintf(message, size, "The picture is too big for the clipboard.");
        return false;
    }
    struct gfx_surface turned;
    if (picture_turned_copy(p, l, t, &turned) < 0) {
        snprintf(message, size, "There isn't enough memory to copy the picture.");
        return false;
    }
    uint8_t *bmp = memory_map(bytes, NULL);
    int64_t n = bmp != NULL ? gfx_bmp_encode(&turned, gfx_surface_rect(&turned), alpha, bmp,
                                             bytes) : -1;
    gfx_surface_free(&turned);
    int err = n > 0 ? clipboard_put_image(bmp, (size_t)n) : -ENOMEM;
    if (bmp != NULL)
        memory_unmap(bmp);
    if (err < 0) {
        snprintf(message, size, "The picture couldn't be copied: %s.", error_name(err));
        return false;
    }
    if (l > 0)
        snprintf(message, size, "Copied at %d x %d: the clipboard holds pictures of up to "
                 "4 MB.", (t.quarter & 1) ? p->level[l].height : p->level[l].width,
                 (t.quarter & 1) ? p->level[l].width : p->level[l].height);
    else
        snprintf(message, size, "Copied. Paste it in Paint with Ctrl+V.");
    return true;
}

/* ------------------------------------------------------- background -- */

static int home_folder(char *out, size_t size)
{
    struct account_entry me;
    if (identity(&me) < 0)
        return -ENOENT;
    snprintf(out, size, "/home/%s", me.name);
    struct file_info info;
    if (file_stat(out, &info) < 0 || info.type != FILE_TYPE_DIR)
        return -ENOENT;
    return 0;
}

/* Shrink the picture (turned) so it just covers w x h (never enlarged). */
static int cover_copy(const struct picture *p, struct turn t, int32_t sw, int32_t sh,
                      struct gfx_surface *out)
{
    bool swap = t.quarter & 1;
    double pw = swap ? p->level[0].height : p->level[0].width;
    double ph = swap ? p->level[0].width : p->level[0].height;
    double s = sw / pw > sh / ph ? sw / pw : sh / ph;
    if (s > 1.0)
        s = 1.0;
    int64_t tw = (int64_t)(pw * s + 0.5), th = (int64_t)(ph * s + 0.5);
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    int l = level_at_least(p, swap ? th : tw, swap ? tw : th);
    struct gfx_surface turned;
    int err = picture_turned_copy(p, l, t, &turned);
    if (err < 0)
        return err;
    if (turned.width == tw && turned.height == th) {
        *out = turned;
        return 0;
    }
    err = gfx_surface_alloc(out, (int32_t)tw, (int32_t)th);
    if (err == 0)
        gfx_image_shrink(out, &turned);
    gfx_surface_free(&turned);
    return err;
}

bool action_set_background(const struct picture *p, struct turn t, char *message, size_t size)
{
    char folder[FILE_PATH_MAX];
    if (home_folder(folder, sizeof folder) < 0) {
        snprintf(message, size, "There is no home folder to keep the background picture in.");
        return false;
    }
    char pictures[FILE_PATH_MAX];
    snprintf(pictures, sizeof pictures, "%s/Pictures", folder);
    int err = dir_create(pictures);
    if (err < 0 && err != -EEXIST)
        strlcpy(pictures, folder, sizeof pictures);
    struct settings *desktop = settings_open("desktop");
    if (desktop == NULL) {
        snprintf(message, size, "The desktop's settings can't be opened.");
        return false;
    }
    /* The name not in use now (the desktop notices a new path). */
    const char *current = settings_get_string(desktop, "wallpaper", "file", "");
    char path[FILE_PATH_MAX];
    snprintf(path, sizeof path, "%s/Background (Photos 1).bmp", pictures);
    if (strcmp(current, path) == 0)
        snprintf(path, sizeof path, "%s/Background (Photos 2).bmp", pictures);
    int32_t sw = 1920, sh = 1080, work;
    wm_screen_size(&sw, &sh, &work);
    if (sw < 320 || sh < 200) {
        sw = 1920;
        sh = 1080;
    }
    struct gfx_surface copy;
    err = cover_copy(p, t, sw, sh, &copy);
    if (err == 0) {
        err = gfx_image_save(path, &copy, gfx_surface_rect(&copy), false);
        gfx_surface_free(&copy);
    }
    if (err == 0) {
        settings_set_string(desktop, "wallpaper", "file", path);
        err = settings_save(desktop);
    }
    settings_close(desktop);
    if (err < 0) {
        snprintf(message, size, "The background couldn't be set: %s.", error_name(err));
        return false;
    }
    snprintf(message, size, "Set as the desktop background (saved as %s).", path_name(path));
    return true;
}

/* ------------------------------------------------------------- delete -- */

static int write_text(const char *path, const char *text)
{
    int h = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (h < 0)
        return h;
    long n = file_write(h, text, strlen(text));
    int err = handle_close(h);
    return n < 0 ? (int)n : (size_t)n != strlen(text) ? -ENOSPC : err;
}

static int copy_file(const char *from, const char *to)
{
    int in = file_open(from, FILE_READ);
    if (in < 0)
        return in;
    int out = file_open(to, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE);
    if (out < 0) {
        handle_close(in);
        return out;
    }
    static uint8_t buffer[64 * 1024];
    int err = 0;
    for (;;) {
        long n = file_read(in, buffer, sizeof buffer);
        if (n <= 0) {
            err = (int)n;
            break;
        }
        long w = file_write(out, buffer, (size_t)n);
        if (w != n) {
            err = w < 0 ? (int)w : -ENOSPC;
            break;
        }
    }
    handle_close(in);
    int closed = handle_close(out);
    if (err == 0)
        err = closed;
    if (err < 0)
        file_delete(to);
    return err;
}

/* "name.jpg" -> "name (2).jpg", "name (3).jpg" ... until free in `dir`. */
static int free_name(const char *dir, const char *name, char *out, size_t size)
{
    const char *dot = strrchr(name, '.');
    size_t stem = dot != NULL && dot != name ? (size_t)(dot - name) : strlen(name);
    for (int n = 1; n < 1000; n++) {
        if (n == 1)
            snprintf(out, size, "%s/%s", dir, name);
        else
            snprintf(out, size, "%s/%.*s (%d)%s", dir, (int)stem, name, n,
                     dot != NULL && dot != name ? dot : "");
        struct file_info info;
        if (file_stat(out, &info) == -ENOENT)
            return 0;
    }
    return -EEXIST;
}

/* Move to ~/.Trash the way Files does (files/trash.c). */
static int move_to_trash(const char *path)
{
    char home[FILE_PATH_MAX], trash[FILE_PATH_MAX], files[FILE_PATH_MAX],
         info_dir[FILE_PATH_MAX], target[FILE_PATH_MAX], info_path[FILE_PATH_MAX + 16];
    int err = home_folder(home, sizeof home);
    if (err < 0)
        return err;
    snprintf(trash, sizeof trash, "%s/.Trash", home);
    snprintf(files, sizeof files, "%s/files", trash);
    snprintf(info_dir, sizeof info_dir, "%s/info", trash);
    const char *dirs[3] = { trash, files, info_dir };
    for (int i = 0; i < 3; i++) {
        err = dir_create(dirs[i]);
        if (err < 0 && err != -EEXIST)
            return err;
    }
    err = free_name(files, path_name(path), target, sizeof target);
    if (err < 0)
        return err;
    snprintf(info_path, sizeof info_path, "%s/%s.trashinfo", info_dir, path_name(target));
    int64_t now = 0;
    unix_time(&now);
    struct date_time dt;
    time_from_unix(now, &dt);
    char text[FILE_PATH_MAX + 96];
    snprintf(text, sizeof text, "[Trash Info]\nPath=%s\nDeletionDate=%d-%02u-%02uT%02u:%02u:%02u\n",
             path, (int)dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
    err = write_text(info_path, text);
    if (err < 0) {
        file_delete(info_path);
        return err;
    }
    err = file_rename(path, target);
    if (err == -EXDEV) {
        /* Another drive: copy, then delete the original. */
        err = copy_file(path, target);
        if (err == 0) {
            err = file_delete(path);
            if (err < 0)
                file_delete(target);
        }
    }
    if (err < 0)
        file_delete(info_path);
    return err;
}

static void delete_error(const char *name, int err, char *message, size_t size)
{
    switch (err) {
    case -EROFS:
        snprintf(message, size, "%s is on a drive that can't be changed, so it can't be "
                 "deleted.", name);
        return;
    case -EACCES:
    case -EPERM:
        snprintf(message, size, "You don't have permission to delete %s.", name);
        return;
    case -ENOENT:
        snprintf(message, size, "%s no longer exists.", name);
        return;
    default:
        snprintf(message, size, "%s couldn't be deleted: %s.", name, error_name(err));
        return;
    }
}

bool action_delete(const char *path, char *message, size_t size)
{
    const char *name = path_name(path);
    struct file_info info;
    int err = file_stat(path, &info);
    if (err == 0 && (info.attributes & FILE_ATTR_READ_ONLY)) {
        snprintf(message, size, "%s is read-only. Clear its read-only mark in its Properties "
                 "to delete it.", name);
        return false;
    }
    if (err == 0)
        err = move_to_trash(path);
    bool trashed = err == 0;
    if (err == -ENOENT && file_stat(path, &info) == 0)
        err = file_delete(path);        /* no Trash to move it to */
    if (err < 0) {
        delete_error(name, err, message, size);
        return false;
    }
    snprintf(message, size, trashed ? "%s was moved to the Trash (restore it from Files)."
                                    : "%s was deleted.", name);
    return true;
}

/* ----------------------------------------------------- save rotation -- */

int photos_save_fail_step;

bool action_save_turn(const char *path, const struct picture *p, struct turn t, char *saved_as,
                      size_t saved_size, char *message, size_t size)
{
    char folder[FILE_PATH_MAX];
    const char *name;
    if (!path_split(path, folder, sizeof folder, &name)) {
        snprintf(message, size, "The picture has no file name to save to.");
        return false;
    }
    bool bmp = p->info.format == GFX_FORMAT_BMP;
    char target[FILE_PATH_MAX];
    if (bmp) {
        strlcpy(target, path, sizeof target);
    } else {
        /* "photo.jpg" -> "photo (turned).bmp" (or (2), ...): a new file. */
        char base[FILE_NAME_MAX];
        const char *dot = strrchr(name, '.');
        size_t stem = dot != NULL && dot != name ? (size_t)(dot - name) : strlen(name);
        snprintf(base, sizeof base, "%.*s (turned).bmp", (int)stem, name);
        if (free_name(folder, base, target, sizeof target) < 0) {
            snprintf(message, size, "No free name to save the turned picture under.");
            return false;
        }
    }
    struct gfx_surface turned;
    if (picture_turned_copy(p, 0, t, &turned) < 0) {
        snprintf(message, size, "There isn't enough memory to turn the picture.");
        return false;
    }
    /* Into a temporary file first: a failed save leaves the old one. */
    char temp[FILE_PATH_MAX + 16], aside[FILE_PATH_MAX + 16];
    snprintf(temp, sizeof temp, "%s.photos~", target);
    int err = gfx_image_save(temp, &turned, gfx_surface_rect(&turned), p->has_alpha);
    gfx_surface_free(&turned);
    /* On the disk before any name changes: otherwise a rename can reach
     * the disk first (the cache writes back later) and a power cut leaves
     * the picture's name over a short or empty file. */
    if (err == 0)
        err = photos_save_fail_step == 1 ? -EIO : fs_sync_path(temp);
    /* The old picture aside (FAT and exFAT can't rename over a file),
     * under a name nobody has, so that it can be put back - not deleted
     * before the new one has its name, as it was. */
    bool moved = false;
    struct file_info info;
    if (err == 0 && bmp && file_stat(target, &info) == 0) {
        err = -EEXIST;
        for (int n = 0; n < 100 && err == -EEXIST; n++) {
            snprintf(aside, sizeof aside, "%s.photos-old%d", target, n);
            if (file_stat(aside, &info) != -ENOENT)
                continue;
            err = file_rename(target, aside);
        }
        moved = err == 0;
    }
    if (err == 0) {
        err = photos_save_fail_step == 2 ? -EIO : file_rename(temp, target);
        if (err < 0 && moved && file_rename(aside, target) == 0)
            moved = false;
    }
    if (err < 0) {
        file_delete(temp);
        if (moved)
            snprintf(message, size, "The turned picture couldn't be saved: %s. The old picture "
                     "is safe in %s.", error_name(err), path_name(aside));
        else if (err == -EROFS)
            snprintf(message, size, "The turned picture can't be saved: the drive can't be "
                     "changed.");
        else if (err == -EACCES || err == -EPERM)
            snprintf(message, size, "You don't have permission to save in this folder.");
        else
            snprintf(message, size, "The turned picture couldn't be saved: %s.",
                     error_name(err));
        return false;
    }
    /* The new name on the disk before the old picture's space is given
     * back (FAT frees clusters in an earlier sector than the name it
     * removes): a power cut then leaves the old picture or the new one. */
    strlcpy(saved_as, target, saved_size);
    err = fs_sync_path(target);
    if (err < 0) {
        snprintf(message, size, "The turned picture was saved, but the disk reported an error "
                 "while storing it: %s.", error_name(err));
        return false;
    }
    if (moved)
        file_delete(aside);
    if (bmp)
        snprintf(message, size, "Saved the turned picture in %s.", name);
    else
        snprintf(message, size, "Saved as %s: Photos saves pictures as BMP files.",
                 path_name(target));
    return true;
}

/* ---------------------------------------------------------- programs -- */

bool action_spawn(const char *program, const char *option, const char *argument, char *message,
                  size_t size)
{
    if (wm_standalone()) {
        snprintf(message, size, "That needs the desktop: without it only one program can "
                 "use the screen.");
        return false;
    }
    action_reap_children();
    if (child_count == MAX_CHILDREN) {
        snprintf(message, size, "Too many programs started from Photos are still running.");
        return false;
    }
    const char *argv[3] = { program, NULL, NULL };
    size_t argc = 1;
    if (option != NULL)
        argv[argc++] = option;
    if (argument != NULL)
        argv[argc++] = argument;
    int64_t pid = spawn(program, argv, argc);
    if (pid < 0) {
        snprintf(message, size, "%s couldn't be started: %s.", program, error_name((int)pid));
        return false;
    }
    children[child_count++] = pid;
    message[0] = '\0';
    return true;
}

void action_reap_children(void)
{
    for (int i = 0; i < child_count;) {
        int code;
        if (wait_child_no_hang(children[i], &code) == children[i]) {
            children[i] = children[--child_count];
            continue;
        }
        i++;
    }
}

bool action_trash_available(void)
{
    char home[FILE_PATH_MAX];
    return home_folder(home, sizeof home) == 0;
}
