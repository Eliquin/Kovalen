/*
 * volumes.c - the drives the sidebar and the "Computer" page show, with
 * names a person would use ("Local disk", "DATA (USB drive)") instead
 * of mount points ("/disk1").
 *
 * FINDING THEM
 * The kernel has no "list the mounts" call for programs, but every mount
 * point is a folder of /, and SYS_FS_INFO ("statfs") describes the volume
 * a path is on: its file system, label, size, free space, whether it is
 * read-only, and which disk it is on ("sata0p1", "usb0", "nvme0"; empty
 * for a volume in memory). So the volumes are found by asking about /
 * and about each folder in it - the same way as the Settings app's
 * Storage page (settings/page_storage.c).
 *
 * ONE VOLUME, SEVERAL FOLDERS
 * Some folders are not volumes of their own but show part of another
 * ("bind mounts": /home and /config are folders of the system disk).
 * They answer with that volume's numbers, so folders whose answers are
 * the same are ONE volume, listed once - under the folder that is its
 * real mount point (/disk rather than /home). Every RAM volume (/ and
 * /tmp) takes from the same memory, so they count as one too.
 *
 * NAMES
 *   in memory (ramfs)          "System (memory)"
 *   the boot files (bootfs)    "Programs" (/bin), "System files" (/res)
 *   a disk on SATA / IDE       "Local disk"
 *   on NVMe                    "NVMe drive"
 *   on USB                     "USB drive"
 * A disk with a label gets it in front: "DATA (USB drive)". Two drives
 * that would be called the same get their folder added: "Local disk
 * (disk1)". The rules are pure functions of the fs_info, so
 * `files --selftest` checks them without any real disks.
 *
 * Nothing here draws.
 */
#include "files.h"

/* Does `device` ("usb0p1") start with `prefix`? */
static bool device_is(const char *device, const char *prefix)
{
    return strncmp(device, prefix, strlen(prefix)) == 0;
}

enum volume_kind volume_kind_of(const struct fs_info *fs)
{
    if (strcmp(fs->type, "ramfs") == 0)
        return VOLUME_MEMORY;
    if (strcmp(fs->type, "bootfs") == 0)
        return VOLUME_SYSTEM;
    if (device_is(fs->device, "usb"))
        return VOLUME_USB;
    if (device_is(fs->device, "nvme"))
        return VOLUME_NVME;
    if (device_is(fs->device, "ram"))
        return VOLUME_MEMORY;
    return VOLUME_DISK;
}

const char *volume_kind_text(enum volume_kind kind)
{
    switch (kind) {
    case VOLUME_MEMORY: return "Memory";
    case VOLUME_SYSTEM: return "System volume";
    case VOLUME_USB:    return "USB drive";
    case VOLUME_NVME:   return "NVMe drive";
    case VOLUME_DISK:   break;
    }
    return "Local disk";
}

/* A label worth showing: not empty, not FAT's "NO NAME", trimmed. */
static void clean_label(const char *label, char *out, size_t size)
{
    while (*label == ' ')
        label++;
    strlcpy(out, label, size);
    size_t n = strlen(out);
    while (n > 0 && out[n - 1] == ' ')
        out[--n] = '\0';
    if (strcmp(out, "NO NAME") == 0)
        out[0] = '\0';
}

void volume_name(const struct fs_info *fs, const char *path, char *out, size_t size)
{
    enum volume_kind kind = volume_kind_of(fs);
    if (kind == VOLUME_MEMORY && strcmp(fs->type, "ramfs") == 0) {
        strlcpy(out, "System (memory)", size);
        return;
    }
    if (kind == VOLUME_SYSTEM) {
        if (strcmp(path, "/bin") == 0)
            strlcpy(out, "Programs", size);
        else if (strcmp(path, "/res") == 0)
            strlcpy(out, "System files", size);
        else
            snprintf(out, size, "System (%s)", path_name(path));
        return;
    }
    char label[sizeof fs->label + 1];
    char raw[sizeof fs->label + 1];
    memcpy(raw, fs->label, sizeof fs->label);
    raw[sizeof fs->label] = '\0';
    clean_label(raw, label, sizeof label);
    const char *what = kind == VOLUME_MEMORY ? "Memory disk" : volume_kind_text(kind);
    if (label[0] != '\0')
        snprintf(out, size, "%s (%s)", label, what);
    else
        strlcpy(out, what, size);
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

uint32_t usage_permille(uint64_t total, uint64_t free)
{
    if (total == 0)
        return 0;
    if (free > total)
        free = total;
    uint64_t used = total - free;
    /* Scaled down first for huge disks, so * 1000 can't overflow. */
    while (total > UINT64_MAX / 1000) {
        total >>= 1;
        used >>= 1;
    }
    return (uint32_t)(used * 1000 / total);
}

void volume_usage_text(const struct fs_info *fs, char *out, size_t size)
{
    char free_text[32], total_text[32];
    if (fs->total_bytes == 0) {
        strlcpy(out, fs->read_only ? "Read-only" : "Size unknown", size);
        return;
    }
    format_bytes_short(fs->total_bytes, total_text, sizeof total_text);
    if (fs->read_only) {
        snprintf(out, size, "%s, read-only", total_text);
        return;
    }
    format_bytes_short(fs->free_bytes, free_text, sizeof free_text);
    snprintf(out, size, "%s free of %s", free_text, total_text);
}

/* Is folder `path` a poorer choice to open a volume at than `other`?
 * /home and /config only show PART of the disk they are on. */
static bool is_bind_folder(const char *path)
{
    return strcmp(path, "/home") == 0 || strcmp(path, "/config") == 0;
}

/* Order: memory first, then disks, NVMe, USB drives, the system volumes
 * last; the same kind by folder. */
static int rank(enum volume_kind kind)
{
    switch (kind) {
    case VOLUME_MEMORY: return 0;
    case VOLUME_DISK:   return 1;
    case VOLUME_NVME:   return 2;
    case VOLUME_USB:    return 3;
    case VOLUME_SYSTEM: return 4;
    }
    return 5;
}

int volumes_add(struct volume *list, int count, int max, const char *path,
                const struct fs_info *info)
{
    struct fs_info fs = *info;
    fs.type[sizeof fs.type - 1] = '\0';
    fs.label[sizeof fs.label - 1] = '\0';
    fs.device[sizeof fs.device - 1] = '\0';
    for (int i = 0; i < count; i++) {
        if (!volume_same(&list[i].fs, &fs))
            continue;
        if (is_bind_folder(list[i].path) && !is_bind_folder(path))
            strlcpy(list[i].path, path, sizeof list[i].path);
        return count;
    }
    if (count >= max)
        return count;
    struct volume *v = &list[count];
    memset(v, 0, sizeof *v);
    strlcpy(v->path, path, sizeof v->path);
    v->fs = fs;
    v->kind = volume_kind_of(&fs);
    return count + 1;
}

void volumes_finish(struct volume *list, int count)
{
    /* Sort (insertion sort: a handful of volumes). */
    for (int i = 1; i < count; i++) {
        struct volume v = list[i];
        int j = i;
        while (j > 0 && (rank(list[j - 1].kind) > rank(v.kind) ||
                         (rank(list[j - 1].kind) == rank(v.kind) &&
                          strcmp(list[j - 1].path, v.path) > 0))) {
            list[j] = list[j - 1];
            j--;
        }
        list[j] = v;
    }
    for (int i = 0; i < count; i++)
        volume_name(&list[i].fs, list[i].path, list[i].name, sizeof list[i].name);
    /* Two the same: add the folder ("Local disk (disk1)"); the first
     * keeps the plain name. */
    for (int i = 0; i < count; i++)
        for (int j = i + 1; j < count; j++)
            if (strcmp(list[i].name, list[j].name) == 0) {
                char longer[sizeof list[j].name];
                snprintf(longer, sizeof longer, "%s (%s)", list[j].name, path_name(list[j].path));
                strlcpy(list[j].name, longer, sizeof list[j].name);
            }
}

int volumes_scan(struct volume *list, int max)
{
    int count = 0;
    struct fs_info fs;
    if (fs_info("/", &fs) == 0)
        count = volumes_add(list, count, max, "/", &fs);
    int dir = file_open("/", FILE_READ | FILE_DIRECTORY);
    if (dir >= 0) {
        struct file_entry entry;
        while (dir_read(dir, &entry) == 1) {
            entry.name[FILE_NAME_MAX - 1] = '\0';
            if (entry.type != FILE_TYPE_DIR)
                continue;
            char path[FILE_PATH_MAX];
            if (path_join("/", entry.name, path) < 0 || fs_info(path, &fs) < 0)
                continue;
            count = volumes_add(list, count, max, path, &fs);
        }
        handle_close(dir);
    }
    volumes_finish(list, count);
    return count;
}

int volume_holding(const struct volume *list, int count, const char *path)
{
    struct fs_info fs;
    if (fs_info(path, &fs) < 0)
        return -1;
    fs.type[sizeof fs.type - 1] = '\0';
    fs.label[sizeof fs.label - 1] = '\0';
    fs.device[sizeof fs.device - 1] = '\0';
    for (int i = 0; i < count; i++)
        if (volume_same(&list[i].fs, &fs))
            return i;
    return -1;
}
