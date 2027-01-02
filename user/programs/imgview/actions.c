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
 *   Delete               to the Trash of Files, with Files' own code
 *                        (user/fileops/trash.c), so Files restores it;
 *                        when there is no Trash (no home folder), for
 *                        good. Clear sentences for a read-only file, a
 *                        read-only drive and missing permission.
 *   Save rotation        a BMP is rewritten turned (safely: a temporary
 *                        file, then renamed); any other format is saved
 *                        as a new BMP next to it - Kovalen writes BMP only.
 *   Copy file path       the path as text on the clipboard.
 *   Open with Paint, Open file location, Properties: other programs,
 *                        started as our children (collected when done).
 */
#include "photos.h"
#include "lib/time.h"
#include "clipboard.h"
#include "fileops/fileops.h"
#include "transfer/client.h"
#include "gfx/bmp.h"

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

void describe_failure(const char *name, int32_t status, uint32_t format, char *out, size_t size)
{
    const char *kind = format != GFX_FORMAT_UNKNOWN ? gfx_image_format_name(format) : NULL;
    if (STATUS_IS_FILE(status)) {
        snprintf(out, size, "%s can't be opened: %s.", name,
                 file_error_text(STATUS_ERRNO(status)));
        return;
    }
    if (loader_status_too_slow(status)) {
        snprintf(out, size, "%s can't be shown: decoding it took far too long, so it was "
                 "stopped. The file may be damaged, or on a very slow drive.", name);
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
               CLIPBOARD_ITEM_LIMIT)
        l++;
    size_t bytes = gfx_bmp_encoded_size(p->level[l].width, p->level[l].height, alpha);
    if (bytes == 0 || bytes > CLIPBOARD_ITEM_LIMIT) {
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

static int own_home(char *out, size_t size)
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
    if (own_home(folder, sizeof folder) < 0) {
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

/* The transferk Photos' Trash jobs go to (NULL: the session's, found
 * through the desktop); the self-test sets its own. */
const char *photos_transfer_service;

#define TRASH_WAIT_MS 2000              /* followed this long, at most     */

/* Move to the Trash by transferk, the Trash's only writer (TR4 review:
 * two writers could pick the same free name there), as Files and the
 * desktop do: the same folder, the same note of where it came from, a
 * free name, a copy and delete across drives; Files shows and restores
 * it. The job is followed for TRASH_WAIT_MS at most, so the window never
 * hangs: one still going after that is said (`*later`), and Transfers
 * has it. The reason of a failure goes to `why` (a sentence; "" when the
 * error says it). */
static int move_to_trash(const char *path, char *why, size_t why_size, bool *later)
{
    char trash[FILE_PATH_MAX];
    why[0] = '\0';
    *later = false;
    int err = trash_folder(trash);
    if (err < 0)
        return err;
    if (trash_put_problem(trash, path, why, why_size) != NULL)
        return -EINVAL;
    struct tc_client c = { .service = -1, .port = -1 };
    err = photos_transfer_service != NULL ? tc_connect_name(&c, photos_transfer_service)
                                          : tc_connect(&c);
    if (err < 0) {
        snprintf(why, why_size, "%s can't go to the Trash now: the transfer service isn't "
                 "running (%s).", path_name(path), error_name(err));
        return err;
    }
    const char *sources[] = { path };
    uint64_t job = 0;
    struct tx_reply r;
    err = tc_job_new(&c, TJ_MOVE, TJ_KEEP_BOTH, TJ_TRASH, NULL, sources, 1, &job, &r);
    if (err < 0) {
        if (r.text[0] != '\0')
            snprintf(why, why_size, "%s can't go to the Trash: %s", path_name(path), r.text);
        tc_close(&c);
        return err;
    }
    uint64_t until = uptime_ms() + TRASH_WAIT_MS;
    uint8_t state = 0;
    while (uptime_ms() < until) {
        struct tx_job_record *recs = NULL;
        uint32_t n = 0;
        if (tc_list(&c, &recs, &n, &r) == 0)
            for (uint32_t i = 0; i < n; i++)
                if (recs[i].job == job) {
                    state = recs[i].state;
                    if (state == TX_FAILED || state == TX_PAUSED || state == TX_WAITING)
                        snprintf(why, why_size, "%s didn't go to the Trash: %s (see "
                                 "Transfers).", path_name(path),
                                 recs[i].text[0] ? recs[i].text : "a file was set aside");
                }
        free(recs);
        if (state == TX_FINISHED || state == TX_CANCELLED || state == TX_FAILED ||
            state == TX_PAUSED || state == TX_WAITING)
            break;
        (void)tc_wait(&c, 20);
    }
    tc_close(&c);
    if (state == TX_FINISHED)
        return 0;
    if (state == TX_CANCELLED)
        return -ECANCELED;
    if (why[0] != '\0')
        return -EIO;
    *later = true;                      /* still going: Transfers has it  */
    return 0;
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
    char why[REPORT_LINE_MAX];
    why[0] = '\0';
    bool trashed = false, later = false;
    if (err == 0 && action_trash_available()) {
        err = move_to_trash(path, why, sizeof why, &later);
        trashed = err == 0;
    } else if (err == 0) {
        err = file_delete(path);        /* no Trash to move it to: asked first */
    }
    if (err < 0) {
        if (why[0] != '\0')
            strlcpy(message, why, size);
        else
            delete_error(name, err, message, size);
        return false;
    }
    snprintf(message, size, later   ? "%s is going to the Trash (Transfers shows it)."
                            : trashed ? "%s was moved to the Trash (restore it from Files)."
                                      : "%s was deleted.", name);
    return true;
}

/* ----------------------------------------------------- save rotation -- */

/*
 * The turned picture is saved by the system's safe save (docs/
 * SAFE_SAVING.md: file_save_begin ... commit): a new private file beside
 * the old one, synced, given the rights the old one has (its mode, and
 * its owner when root saves) and put in its place in one step. It used
 * to be written to "TARGET.photos~" and renamed over the picture (audit
 * 18 M2, K1881): the new file was the saver's, 0644 - a private 0600
 * photo became readable by every account - an existing "X.photos~" was
 * overwritten, and a read-only picture was replaced. Now a read-only
 * picture is refused (-EACCES), and a new "(turned).bmp" of a picture of
 * another format gets that picture's mode: as private as it was.
 */
static int save_bmp(const char *target, const char *source, bool new_file,
                    const struct gfx_surface *s, bool alpha)
{
    struct gfx_rect r = gfx_surface_rect(s);
    size_t size = gfx_bmp_encoded_size(r.w, r.h, alpha);
    if (size == 0)
        return -EFBIG;
    int err = 0;
    uint8_t *data = memory_map(size, &err);
    if (data == NULL)
        return err < 0 ? err : -ENOMEM;
    int64_t length = gfx_bmp_encode(s, r, alpha, data, size);
    struct file_save save;
    err = length < 0 ? -EINVAL : file_save_begin(&save, target);
    if (err == 0) {
        struct file_info from;
        /* A new file: the source picture's permissions (FILE_MODE_BITS),
         * not the default 0644; settled on the still-private temporary
         * before it gets its name. */
        if (new_file && file_stat(source, &from) == 0)
            save.mode = from.mode & FILE_MODE_BITS;
        err = file_save_write(&save, data, (size_t)length);
        if (err < 0)
            file_save_abort(&save);
        else
            err = file_save_commit(&save);
    }
    memory_unmap(data);
    return err;
}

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
    int err = save_bmp(target, path, !bmp, &turned, p->has_alpha);
    gfx_surface_free(&turned);
    if (err < 0) {
        if (err == -EROFS)
            snprintf(message, size, "The turned picture can't be saved: the drive can't be "
                     "changed.");
        else if (err == -EACCES || err == -EPERM)
            snprintf(message, size, bmp ? "The picture is read-only, or you don't have "
                     "permission to save in this folder." : "You don't have permission to "
                     "save in this folder.");
        else if (err == -EFBIG)
            snprintf(message, size, "The picture is too large to save as a BMP file.");
        else
            snprintf(message, size, "The turned picture couldn't be saved: %s.",
                     error_name(err));
        return false;
    }
    strlcpy(saved_as, target, saved_size);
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
    return own_home(home, sizeof home) == 0;
}

bool action_copy_path(const char *path, char *message, size_t size)
{
    size_t n = strlen(path);
    int err = n > 0 ? clipboard_put_text(path, n) : -EINVAL;
    if (err < 0)
        snprintf(message, size, "The path couldn't be copied: %s.", error_name(err));
    else
        snprintf(message, size, "Copied the path of %s.", path_name(path));
    return err >= 0;
}
