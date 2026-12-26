/*
 * drop.c - the rules of drag and drop, and what opens a file.
 *
 * The window protocol (user/wm/protocol.h, "DRAG AND DROP") only carries
 * a list of paths from the program the drag started in, through the
 * desktop, to the program under the pointer. That program - Files, or
 * the desktop itself for its icons - decides here what a drop would do,
 * tells the desktop (so the pointer can show "copy", "move" or "no"),
 * and on the drop does it with fileops.c, with its own rights.
 *
 * COPY OR MOVE (as Windows Explorer chooses)
 *   Ctrl held          copy (Ctrl wins over Shift)
 *   Shift held         move
 *   neither            move within a volume (a rename: instant, nothing
 *                      written), copy to another volume (a USB stick
 *                      keeps its files)
 * The source says what it allows: Files allows no move out of a folder
 * that can't be changed (a read-only volume). A default it doesn't allow
 * falls back to the other action; a key's explicit wish doesn't.
 *
 * WHAT IS REFUSED (drop_problem; the same checks a paste makes, from
 * paste_problem): a folder into itself or one of its own folders, a
 * destination that can't be changed, moving a volume, moving items into
 * the folder they are already in (nothing would happen), and a source
 * that is gone. One refused item refuses the whole drop, so a drop never
 * does half of what the pointer showed.
 *
 * ON THE TRASH (trash_drop_decide): always a move to the Trash, Ctrl or
 * Shift or not - trash_put, as Delete does it. Refused, in Delete's
 * words: volumes, the Trash itself and what is in it already, items a
 * read-only volume (or a folder that can't be changed) can't give away.
 */
#include "fileops/fileops.h"

uint32_t drop_choose(bool same_volume, bool ctrl, bool shift, uint32_t allowed)
{
    allowed &= DROP_COPY | DROP_MOVE;
    if (ctrl)
        return allowed & DROP_COPY;
    if (shift)
        return allowed & DROP_MOVE;
    uint32_t wanted = same_volume ? DROP_MOVE : DROP_COPY;
    if (allowed & wanted)
        return wanted;
    return allowed & (DROP_COPY | DROP_MOVE);   /* the other one, or none */
}

bool volume_same(const struct fs_info *a, const struct fs_info *b)
{
    /* Every ramfs takes from the same RAM; their counts can differ by a
     * few blocks a moment apart, so the type alone says they are one. */
    if (strcmp(a->type, "ramfs") == 0 && strcmp(b->type, "ramfs") == 0)
        return true;
    return strcmp(a->type, b->type) == 0 && strcmp(a->label, b->label) == 0 &&
           strcmp(a->device, b->device) == 0 && a->total_bytes == b->total_bytes &&
           a->free_bytes == b->free_bytes && a->block_size == b->block_size &&
           a->read_only == b->read_only;
}

bool same_volume_paths(const char *a, const char *b)
{
    struct fs_info fa, fb;
    if (fs_info(a, &fa) < 0 || fs_info(b, &fb) < 0)
        return false;               /* can't tell: copying keeps the original */
    return volume_same(&fa, &fb);
}

const char *drop_problem(const char *const *paths, size_t count, const char *dest,
                         uint32_t action, char *buffer, size_t size)
{
    if (count == 0) {
        strlcpy(buffer, "There is nothing to drop.", size);
        return buffer;
    }
    if (action != DROP_COPY && action != DROP_MOVE) {
        strlcpy(buffer, "Neither copying nor moving is allowed here.", size);
        return buffer;
    }
    bool cut = action == DROP_MOVE;
    for (size_t i = 0; i < count; i++) {
        const char *problem = paste_problem(paths[i], dest, cut, buffer, size);
        if (problem != NULL)
            return problem;
    }
    return NULL;
}

uint32_t drop_decide(const char *const *paths, size_t count, const char *dest, bool ctrl,
                     bool shift, uint32_t allowed, char *why, size_t why_size)
{
    char scratch[REPORT_LINE_MAX];
    if (why == NULL || why_size == 0) {
        why = scratch;
        why_size = sizeof scratch;
    }
    why[0] = '\0';
    if (count == 0) {
        strlcpy(why, "There is nothing to drop.", why_size);
        return 0;
    }
    uint32_t action = drop_choose(same_volume_paths(paths[0], dest), ctrl, shift, allowed);
    if (action == 0) {
        strlcpy(why, ctrl ? "These items can't be copied from where they are."
                          : "These items can't be moved from where they are.", why_size);
        return 0;
    }
    if (drop_problem(paths, count, dest, action, why, why_size) != NULL)
        return 0;
    return action;
}

/* ------------------------------------------------ a drop on the Trash -- */

const char *trash_drop_problem(const char *const *paths, size_t count, const char *trash,
                               uint32_t allowed, char *buffer, size_t size)
{
    if (count == 0) {
        strlcpy(buffer, "There is nothing to drop.", size);
        return buffer;
    }
    if (trash == NULL || trash[0] == '\0') {
        strlcpy(buffer, "You have no home folder, so there is no Trash.", size);
        return buffer;
    }
    /* Item by item, Delete's checks in Delete's words: Files' (volumes,
     * a folder that can't be changed), then trash_put's own. */
    for (size_t i = 0; i < count; i++) {
        const char *path = paths[i];
        if (path_is_root(path) || path_is_top_level(path)) {
            strlcpy(buffer, "The folders right under / are volumes: they can't be moved to "
                    "the Trash.", size);
            return buffer;
        }
        if (trash_put_problem(trash, path, buffer, size) != NULL)
            return buffer;
        struct file_info info;
        int err = file_lstat(path, &info);
        if (err < 0) {
            snprintf(buffer, size, "Couldn't find %s: %s.", path, error_name(err));
            return buffer;
        }
        char parent[FILE_PATH_MAX];
        path_parent(path, parent);
        const char *problem = folder_write_problem(parent);
        if (problem != NULL) {
            strlcpy(buffer, problem, size);
            return buffer;
        }
    }
    /* Everything could go; the source must let it be moved away. */
    if (!(allowed & DROP_MOVE)) {
        strlcpy(buffer, "These items can't be moved from where they are.", size);
        return buffer;
    }
    return NULL;
}

uint32_t trash_drop_decide(const char *const *paths, size_t count, const char *trash,
                           uint32_t allowed, char *why, size_t why_size)
{
    char scratch[REPORT_LINE_MAX];
    if (why == NULL || why_size == 0) {
        why = scratch;
        why_size = sizeof scratch;
    }
    why[0] = '\0';
    /* Always a move to the Trash: Ctrl and Shift don't change it. */
    return trash_drop_problem(paths, count, trash, allowed, why, why_size) != NULL ? 0
                                                                                   : DROP_MOVE;
}

bool is_program_file(const char *path)
{
    int h = file_open(path, FILE_READ);
    if (h < 0)
        return false;
    char magic[4];
    long n = file_read(h, magic, sizeof magic);
    handle_close(h);
    return n == 4 && memcmp(magic, "\x7f" "ELF", 4) == 0;
}

const char *kind_icon_name(enum item_kind kind)
{
    switch (kind) {
    case KIND_FOLDER:  return "folder";
    case KIND_IMAGE:   return "image";
    case KIND_PROGRAM: return "app";
    case KIND_TEXT:
    case KIND_FILE:
    case KIND_AUDIO:
    case KIND_VIDEO:
    case KIND_SHORTCUT:
    case KIND_COUNT:
        break;
    }
    return "file";
}

void open_program_for(const char *path, enum item_kind kind, char *out)
{
    const char *name = path_name(path);
    const char *program;
    if (kind == KIND_PROGRAM || is_program_file(path))
        program = path;
    else if (kind != KIND_IMAGE && kind != KIND_AUDIO && kind != KIND_VIDEO &&
             name_is_archive(name))
        program = KONDENSAR_APP;
    else if (kind == KIND_IMAGE)
        program = "imgview";
    else if (kind == KIND_AUDIO)
        program = "music";
    else if (kind == KIND_VIDEO)
        program = "video";
    else
        program = "notepad";
    strlcpy(out, program, FILE_PATH_MAX);
}
