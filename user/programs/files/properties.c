/*
 * properties.c - the Properties window: `files --properties PATH`.
 *
 * WHAT IT SHOWS
 * Like the Properties box of Windows, one page (a kui window):
 *
 *   [icon] notes.txt
 *   ------------------------------------------------
 *   Type:       Text document
 *   Location:   /tmp
 *   Size:       12.4 KB (12,697 bytes)
 *   ------------------------------------------------
 *   Created:    2026-12-04 10:12
 *   Modified:   2026-12-04 10:15
 *   ------------------------------------------------
 *   Permissions
 *   Owner:      user        Group: users
 *                    Read   Write   Run
 *   Owner            [x]    [x]     [ ]
 *   Group            [x]    [ ]     [ ]
 *   Everyone else    [x]    [ ]     [ ]
 *   As text: rw-r--r--   As a number: 644
 *   ------------------------------------------------
 *                               [ OK ] [Cancel] [Apply]
 *
 * A folder's size is counted by a kui task (a worker thread: it may hold
 * thousands of files, on a slow USB disk): the numbers grow as it goes
 * (a timer describes the window again), and the window answers and can
 * be closed all along (closing cancels the count). A volume (a folder
 * right under /) shows its file system, used and free space instead.
 * FAT32 keeps no owners and no rwx: only a "read-only" mark per file, so
 * there the grid becomes a single Read-only box.
 *
 * WHO MAY CHANGE WHAT
 * The kernel decides (vfs_chmod): only the file's owner or root, never on
 * a read-only volume. This window just doesn't offer what would be
 * refused, says why, and still reports the kernel's answer if it says no.
 * After a change the file is read back, so the boxes always show what
 * the disk really kept. Changing permissions is the person's to do: the
 * boxes, Apply and an OK that would apply are KUI_PERSON_ONLY, so an
 * agent can read the page (the meaning tree) but not change it.
 *
 * It is its own process and window, so several can be open, and the
 * explorer (or the desktop) that opened it isn't blocked meanwhile.
 */
#include "files.h"

#define PROP_W       460
#define PAD          20
#define LABEL_W      100
#define LINE_H       24
#define BIG_ICON     32
#define COL_W        70
#define BUTTON_W     88
#define BUTTON_H     30
#define FOOTER_H     (BUTTON_H + 24)
#define MESSAGE_H    34         /* room kept for "Saved." / an error   */
#define TICK_MS      150        /* the count's numbers, this often       */
#define COUNT_QUEUE_MAX 200000  /* folders waiting to be counted: beyond */
                                /* this, they count as unreadable        */

enum prop_msg {
    PM_NONE, PM_KEYS, PM_CLOSE, PM_OK, PM_CANCEL, PM_APPLY, PM_STICKY, PM_READ_ONLY,
    PM_COUNTED, PM_TICK,
    PM_PERM_0,                  /* ... PM_PERM_0 + 8: the rwx boxes, bit 0400 >> n */
};

/* The folder count, shared with its worker: the numbers are written by
 * it and read by the window (atomically: a torn read only shows a
 * number a moment old). */
struct count {
    char              path[FILE_PATH_MAX];
    volatile uint64_t bytes;
    volatile uint32_t files, folders, unreadable;
};

static struct {
    kui_app          *kapp;
    char              path[FILE_PATH_MAX];
    char              name[FILE_NAME_MAX + 64];
    char              type[64];
    char              location[FILE_PATH_MAX];
    struct file_info  info;
    struct fs_info    fs;
    bool              have_fs;
    uint32_t          serial;           /* the volume's, as disks.conf names it */
    bool              is_root, is_volume, is_folder;
    enum icon_id      icon_id;
    /* A shortcut: where it leads ("" when it can't be read). */
    bool              is_shortcut, target_missing;
    char              target[FILE_PATH_MAX + 16];

    /* The folder count (not for volumes). */
    bool              counting, counted;
    int               count_task, count_timer;
    struct count      count;

    /* Permissions. */
    char              owner[ACCOUNT_NAME_MAX + 16], group[ACCOUNT_NAME_MAX + 16];
    bool              fat;              /* only "read-only" is kept     */
    bool              can_edit;
    char              note[240];
    uint32_t          mode, saved_mode; /* FILE_MODE_BITS               */
    char              message[200];
    bool              message_error;
    bool              agent;            /* the message is an agent's    */
} p;

/* ------------------------------------------------------------ helpers -- */

/* 12345678 -> "12,345,678". */
static void with_commas(uint64_t n, char *out, size_t size)
{
    char digits[32];
    snprintf(digits, sizeof digits, "%lu", (unsigned long)n);
    size_t len = strlen(digits), o = 0;
    for (size_t i = 0; i < len && o + 2 < size; i++) {
        if (i > 0 && (len - i) % 3 == 0)
            out[o++] = ',';
        out[o++] = digits[i];
    }
    out[o < size ? o : size - 1] = '\0';
}

/* Add `more` to the text in `out` (cut to fit). */
static void append(char *out, const char *more, size_t size)
{
    size_t used = strlen(out);
    if (used + 1 < size)
        strlcpy(out + used, more, size - used);
}

/* "12.4 KB (12,697 bytes)", or just "512 bytes". */
static void size_text(uint64_t bytes, char *out, size_t size)
{
    char short_text[32], exact[32];
    format_bytes_short(bytes, short_text, sizeof short_text);
    if (bytes < 1024) {
        strlcpy(out, short_text, size);
        return;
    }
    with_commas(bytes, exact, sizeof exact);
    snprintf(out, size, "%s (%s bytes)", short_text, exact);
}

/* "rwxr-x--T" style text of the nine bits (plus sticky in the last). */
static void mode_text(uint32_t mode, char out[10])
{
    static const char letters[] = "rwxrwxrwx";
    for (int i = 0; i < 9; i++)
        out[i] = (mode & (0400u >> i)) ? letters[i] : '-';
    if (mode & FILE_MODE_STICKY)
        out[8] = (mode & FILE_MODE_OTHER_X) ? 't' : 'T';
    out[9] = '\0';
}

/* Why the kernel said no, in words. */
static const char *refusal(int err)
{
    switch (err) {
    case -EPERM:  return "only the owner or root may change them";
    case -EACCES: return "you aren't allowed to";
    case -EROFS:  return "the volume is read-only";
    case -ENOSYS: return "this file system can't store them";
    case -ENOENT: return "it isn't there any more";
    default:      return error_name(err);
    }
}

/* ------------------------------------------------------------ loading -- */

static void find_account_names(void)
{
    struct account_entry accounts[ACCOUNT_LIST_MAX];
    long n = account_list(accounts, ACCOUNT_LIST_MAX);
    snprintf(p.owner, sizeof p.owner, "account %u", p.info.uid);
    snprintf(p.group, sizeof p.group, "group %u", p.info.gid);
    bool owner_found = false, group_found = false;
    for (long i = 0; i < n; i++) {
        if (!owner_found && accounts[i].uid == p.info.uid) {
            strlcpy(p.owner, accounts[i].name, sizeof p.owner);
            owner_found = true;
        }
        if (!group_found && accounts[i].gid == p.info.gid) {
            strlcpy(p.group, accounts[i].group, sizeof p.group);
            group_found = true;
        }
    }
}

/* Decide whether the permissions can be changed here, and say why not. */
static void decide_editing(void)
{
    struct account_entry me;
    bool known = identity(&me) == 0;
    p.fat = p.have_fs && strncmp(p.fs.type, "fat", 3) == 0;     /* fat32, fat16, fat12 */
    bool stores_modes = p.have_fs && (p.fat || strcmp(p.fs.type, "ramfs") == 0);
    p.can_edit = false;
    if (!p.have_fs || p.fs.read_only) {
        snprintf(p.note, sizeof p.note, "This volume is read-only%s, so its files can't be "
                 "changed - their permissions neither.",
                 p.have_fs && (strcmp(p.fs.type, "ntfs") == 0 || strcmp(p.fs.type, "exfat") == 0)
                     ? " (Kovalen only reads Windows disks)"
                 : p.have_fs && strcmp(p.fs.type, "ext4") == 0
                     ? " (Kovalen only reads Linux disks for now)" : "");
    } else if (!stores_modes) {
        snprintf(p.note, sizeof p.note, "The %s file system can't store permissions.",
                 p.fs.type);
    } else if (p.fat && p.is_volume) {
        strlcpy(p.note, "The top folder of a FAT disk can't be made read-only.",
                sizeof p.note);
    } else if (!known || (me.uid != 0 && me.uid != p.info.uid)) {
        snprintf(p.note, sizeof p.note, "Only %s (the owner)%s can change these%s%s.",
                 p.owner, p.info.uid == 0 ? "" : " or root", known ? ". You are " : "",
                 known ? me.name : "");
    } else {
        p.can_edit = true;
        if (p.fat)
            strlcpy(p.note, "FAT32 disks keep no owners and no rwx permissions: only a "
                    "read-only mark per file (Windows sees it too).", sizeof p.note);
        else if (me.uid == 0 && p.info.uid != 0)
            strlcpy(p.note, "You are root, so you may change these.", sizeof p.note);
        else
            strlcpy(p.note, "You own this, so you may change these.", sizeof p.note);
    }
}

/* 0, or an error (the file isn't there...). */
static int load(const char *path)
{
    int err = path_resolve("/", path, p.path);
    if (err < 0)
        return err;
    err = file_stat(p.path, &p.info);
    if (err < 0)
        return err;
    p.have_fs = fs_info(p.path, &p.fs) == 0;
    p.serial = 0;
    if (p.have_fs) {
        p.fs.type[sizeof p.fs.type - 1] = '\0';
        p.fs.label[sizeof p.fs.label - 1] = '\0';
        p.fs.device[sizeof p.fs.device - 1] = '\0';
        struct volume_device volumes[MAX_VOLUMES];
        long n = volume_list(volumes, MAX_VOLUMES);
        for (long i = 0; i < n && i < MAX_VOLUMES; i++)
            if (strcmp(volumes[i].name, p.fs.device) == 0)
                p.serial = volumes[i].serial;
    }
    p.is_root = path_is_root(p.path);
    p.is_volume = path_is_top_level(p.path) && p.info.type == FILE_TYPE_DIR;
    p.is_folder = p.info.type == FILE_TYPE_DIR;
    path_parent(p.path, p.location);

    const char *name = path_name(p.path);
    if (p.is_root) {
        strlcpy(p.name, "Computer", sizeof p.name);
        strlcpy(p.type, "All volumes (the root folder)", sizeof p.type);
        p.icon_id = ICON_DISK;
    } else if (p.is_volume) {
        /* The friendly name the sidebar shows: "DATA (USB drive)". */
        if (p.have_fs)
            volume_name(&p.fs, p.path, p.name, sizeof p.name);
        else
            strlcpy(p.name, p.path, sizeof p.name);
        snprintf(p.type, sizeof p.type, "%s",
                 p.have_fs ? volume_kind_text(volume_kind_of(&p.fs)) : "Volume");
        p.icon_id = ICON_DISK;
    } else {
        strlcpy(p.name, name, sizeof p.name);
        enum item_kind kind = kind_for(p.location, name, p.info.type);
        type_text_for(kind, name, p.type, sizeof p.type);
        p.icon_id = icon_for_kind(kind);
        if (kind == KIND_SHORTCUT) {
            /* Shown by the name it shows, with its target's picture and
             * where it leads (as Windows' Shortcut tab, read-only). */
            p.is_shortcut = true;
            shortcut_display_name(name, p.name, sizeof p.name);
            char target[FILE_PATH_MAX];
            enum item_kind target_kind = KIND_FILE;
            target[0] = '\0';
            int err = shortcut_resolve(p.path, target, &target_kind);
            if (err == 0) {
                strlcpy(p.target, target, sizeof p.target);
                p.icon_id = icon_for_kind(target_kind);
            } else if (err == -ENOENT) {
                snprintf(p.target, sizeof p.target, "%s (not found)", target);
                p.target_missing = true;
            } else {
                strlcpy(p.target, "(not a readable shortcut)", sizeof p.target);
                p.target_missing = true;
            }
        }
    }
    p.counting = p.is_folder && !p.is_volume && !p.is_root;
    p.mode = p.saved_mode = p.info.mode & FILE_MODE_BITS;
    find_account_names();
    decide_editing();
    return 0;
}


/* ------------------------------------------------------------ counting -- */

/*
 * Add up everything below the folder. Unlike tree_count (made for
 * copying, where an unreadable folder must stop everything), a folder
 * that can't be read is counted and skipped: the rest still adds up.
 * Breadth first, with the folders still to read in a list on the heap -
 * a worker has 512 KiB of stack, and a deep tree (made elsewhere, with
 * hostile names) must not overflow it. The list is bounded
 * (COUNT_QUEUE_MAX): what doesn't fit is counted as unreadable.
 */
static char *copy_path(const char *path)
{
    size_t n = strlen(path) + 1;
    char *copy = malloc(n);
    if (copy != NULL)
        memcpy(copy, path, n);
    return copy;
}

static int64_t count_work(void *data, const kui_task *task)
{
    struct count *c = data;
    char **queue = NULL;
    size_t head = 0, tail = 0, capacity = 0;
    char *first = copy_path(c->path);
    if (first == NULL)
        return -ENOMEM;
    queue = malloc(16 * sizeof *queue);
    if (queue == NULL) {
        free(first);
        return -ENOMEM;
    }
    capacity = 16;
    queue[tail++] = first;
    int64_t result = 0;
    while (head < tail) {
        char *path = queue[head++];
        if (kui_task_cancelled(task)) {
            free(path);
            result = -ECANCELED;
            continue;                   /* (frees the rest) */
        }
        struct listing l;
        if (listing_load(&l, path) < 0) {
            __atomic_add_fetch(&c->unreadable, 1, __ATOMIC_RELAXED);
            free(path);
            continue;
        }
        for (size_t i = 0; i < l.count && !kui_task_cancelled(task); i++) {
            const struct item *it = &l.items[i];
            if (it->kind != KIND_FOLDER) {
                __atomic_add_fetch(&c->files, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&c->bytes, it->size, __ATOMIC_RELAXED);
                continue;
            }
            __atomic_add_fetch(&c->folders, 1, __ATOMIC_RELAXED);
            char child[FILE_PATH_MAX];
            if (path_join(path, item_name(&l, it), child) < 0 ||
                tail - head >= COUNT_QUEUE_MAX) {
                __atomic_add_fetch(&c->unreadable, 1, __ATOMIC_RELAXED);
                continue;
            }
            if (tail == capacity) {
                /* Move what is left to the front before growing. */
                memmove(queue, queue + head, (tail - head) * sizeof *queue);
                tail -= head;
                head = 0;
                if (tail == capacity) {
                    char **more = realloc(queue, capacity * 2 * sizeof *queue);
                    if (more == NULL) {
                        __atomic_add_fetch(&c->unreadable, 1, __ATOMIC_RELAXED);
                        continue;
                    }
                    queue = more;
                    capacity *= 2;
                }
            }
            char *copy = copy_path(child);
            if (copy == NULL) {
                __atomic_add_fetch(&c->unreadable, 1, __ATOMIC_RELAXED);
                continue;
            }
            queue[tail++] = copy;
        }
        listing_free(&l);
        free(path);
    }
    free(queue);
    return kui_task_cancelled(task) ? -ECANCELED : result;
}

/* -------------------------------------------------------------- the view -- */

static kui_id prop_root(void)
{
    return kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("properties"));
}

kui_id properties_perm_id(int bit)
{
    kui_id grid = kui_child_id(kui_child_id(prop_root(), kui_key("page")), kui_key("grid"));
    kui_id row = kui_child_id(grid, kui_key_n("row", (uint64_t)(bit / 3)));
    kui_id cell = kui_child_id(row, kui_key_n("cell", (uint64_t)(bit % 3)));
    return kui_child_id(cell, kui_key_n("perm", (uint64_t)(bit % 3)));
}

kui_id properties_button_id(const char *key)
{
    return kui_child_id(kui_child_id(prop_root(), kui_key("footer")), kui_key(key));
}

static void label_row(kui_ui *ui, uint64_t key, const char *label, const char *value)
{
    kui_row(ui, .key = key, .width = KUI_GROW, .height = KUI_FIXED(LINE_H),
            .align_y = KUI_CENTER, .name = label) {
        kui_text(ui, label, KUI_KEY("label"), .width = KUI_FIXED(LABEL_W),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_text(ui, value, KUI_KEY("value"), .width = KUI_GROW, .flags = KUI_CLIP);
    }
}

static void line(kui_ui *ui, uint64_t key)
{
    kui_column(ui, .key = key, .width = KUI_GROW, .height = KUI_FIXED(12),
               .pad = { .top = 5, .bottom = 6 })
        kui_separator(ui);
}

static uint32_t perm_flags(void)
{
    return (p.can_edit ? 0 : KUI_DISABLED) | KUI_PERSON_ONLY;
}

static void permissions(kui_ui *ui)
{
    char text[FILE_PATH_MAX + 64];
    kui_text(ui, "Permissions", KUI_KEY("perm-title"), .font = KUI_FONT(KUI_F_STRONG),
             .height = KUI_FIXED(LINE_H + 2), .width = KUI_GROW);
    if (p.fat) {
        label_row(ui, kui_key("owner"), "Owner:", "the disk's owner (FAT32 keeps none per file)");
        kui_checkbox(ui, "Read-only (nobody can change it)", KUI_KEY("read-only"),
                     .checked = (p.mode & FILE_MODE_ALL_W) == 0, .msg = PM_READ_ONLY,
                     .flags = perm_flags(), .height = KUI_FIXED(LINE_H + 2));
    } else {
        snprintf(text, sizeof text, "%s        Group: %s", p.owner, p.group);
        label_row(ui, kui_key("owner"), "Owner:", text);
        static const char *const file_columns[3] = { "Read", "Write", "Run" };
        static const char *const folder_columns[3] = { "List", "Change", "Enter" };
        static const char *const rows[3] = { "Owner", "Group", "Everyone else" };
        const char *const *columns = p.is_folder ? folder_columns : file_columns;
        kui_column(ui, KUI_KEY("grid"), .width = KUI_GROW, .gap = 1, .name = "Permissions") {
            kui_row(ui, KUI_KEY("heads"), .width = KUI_GROW, .height = KUI_FIXED(LINE_H)) {
                kui_box(ui, .width = KUI_FIXED(LABEL_W));
                for (int c = 0; c < 3; c++)
                    kui_text(ui, columns[c], KUI_KEY_N("head", (uint64_t)c),
                             .width = KUI_FIXED(COL_W), .text_align = KUI_CENTER,
                             .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
            for (int r = 0; r < 3; r++)
                kui_row(ui, KUI_KEY_N("row", (uint64_t)r), .width = KUI_GROW,
                        .height = KUI_FIXED(LINE_H), .align_y = KUI_CENTER, .name = rows[r]) {
                    kui_text(ui, rows[r], KUI_KEY("label"), .width = KUI_FIXED(LABEL_W),
                             .pad = { .left = 8 });
                    for (int c = 0; c < 3; c++) {
                        int bit = r * 3 + c;
                        static char names[9][48];
                        snprintf(names[bit], sizeof names[bit], "%s: %s", rows[r], columns[c]);
                        kui_row(ui, KUI_KEY_N("cell", (uint64_t)c), .width = KUI_FIXED(COL_W),
                                .align_x = KUI_CENTER, .align_y = KUI_CENTER) {
                            kui_checkbox(ui, "", KUI_KEY_N("perm", (uint64_t)c),
                                         .checked = (p.mode & (0400u >> bit)) != 0,
                                         .msg = PM_PERM_0 + (uint32_t)bit, .name = names[bit],
                                         .flags = perm_flags());
                        }
                    }
                }
        }
        if (p.is_folder)
            kui_checkbox(ui, "Only owners may delete or rename what's inside (sticky)",
                         KUI_KEY("sticky"), .checked = (p.mode & FILE_MODE_STICKY) != 0,
                         .msg = PM_STICKY, .flags = perm_flags(),
                         .height = KUI_FIXED(LINE_H + 4));
        char letters[10];
        mode_text(p.mode, letters);
        snprintf(text, sizeof text, "As text: %s      As a number: %o%s", letters,
                 p.mode & 0777u, (p.mode & FILE_MODE_STICKY) ? " (+ sticky)" : "");
        kui_text(ui, text, KUI_KEY("mode"), .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_2), .width = KUI_GROW,
                 .pad = { .top = 3, .bottom = 6 });
    }
    kui_text(ui, p.note, KUI_KEY("note"), .font = KUI_FONT(KUI_F_CAPTION),
             .color = KUI_TOKEN(KUI_C_TEXT_2), .width = KUI_GROW, .flags = KUI_WRAP,
             .name = "Who may change these");
    kui_text(ui, p.message, KUI_KEY("message"), .font = KUI_FONT(KUI_F_CAPTION),
             .color = KUI_TOKEN(p.message_error ? KUI_C_DANGER : KUI_C_GOOD), .width = KUI_GROW,
             .height = KUI_FIXED(MESSAGE_H), .flags = KUI_WRAP | KUI_CLIP,
             .pad = { .top = 6 }, .name = "What Apply did");
}

static void sizes(kui_ui *ui)
{
    char text[FILE_PATH_MAX + 64], more[64];
    if (p.is_volume || p.is_root) {
        if (!p.have_fs || p.is_root)
            return;
        if (p.fs.device[0] != '\0')
            label_row(ui, kui_key("disk"), "Disk:", p.fs.device);
        if (p.serial != 0) {                /* what a rule in disks.conf names */
            snprintf(text, sizeof text, "%04X-%04X", (unsigned)(p.serial >> 16),
                     (unsigned)(p.serial & 0xffff));
            label_row(ui, kui_key("serial"), "Serial number:", text);
        }
        snprintf(text, sizeof text, "%s%s", p.fs.type, p.fs.read_only ? ", read-only" : "");
        label_row(ui, kui_key("fs"), "File system:", text);
        uint64_t used = p.fs.total_bytes > p.fs.free_bytes ? p.fs.total_bytes - p.fs.free_bytes
                                                           : 0;
        size_text(used, text, sizeof text);
        label_row(ui, kui_key("used"), "Used space:", text);
        size_text(p.fs.free_bytes, text, sizeof text);
        label_row(ui, kui_key("free"), "Free space:", text);
        size_text(p.fs.total_bytes, text, sizeof text);
        label_row(ui, kui_key("capacity"), "Capacity:", text);
        /* The same slim bar as the sidebar's: orange then red as it fills. */
        kui_row(ui, KUI_KEY("bar"), .width = KUI_GROW, .height = KUI_FIXED(20),
                .align_y = KUI_CENTER) {
            kui_box(ui, .width = KUI_FIXED(LABEL_W));
            if (p.fs.total_bytes > 0)
                kui_progress(ui, KUI_KEY("used"), .width = KUI_GROW, .height = KUI_FIXED(6),
                             .min = 0, .max = 1000, .warn_at = 900, .danger_at = 970,
                             .value = (int32_t)usage_permille(p.fs.total_bytes,
                                                              p.fs.free_bytes),
                             .name = "Used space");
        }
        return;
    }
    if (!p.is_folder) {
        size_text(p.info.size, text, sizeof text);
        label_row(ui, kui_key("size"), "Size:", text);
        return;
    }
    uint64_t bytes = __atomic_load_n(&p.count.bytes, __ATOMIC_RELAXED);
    uint32_t files = __atomic_load_n(&p.count.files, __ATOMIC_RELAXED);
    uint32_t folders = __atomic_load_n(&p.count.folders, __ATOMIC_RELAXED);
    uint32_t unreadable = __atomic_load_n(&p.count.unreadable, __ATOMIC_RELAXED);
    size_text(bytes, text, sizeof text);
    if (p.counting)
        append(text, "  (counting...)", sizeof text);
    label_row(ui, kui_key("size"), "Size:", text);
    char f[32], d[32];
    with_commas(files, f, sizeof f);
    with_commas(folders, d, sizeof d);
    snprintf(text, sizeof text, "%s file%s, %s folder%s", f, files == 1 ? "" : "s", d,
             folders == 1 ? "" : "s");
    if (unreadable > 0) {
        snprintf(more, sizeof more, "; %u couldn't be read", unreadable);
        append(text, more, sizeof text);
    }
    label_row(ui, kui_key("contains"), "Contains:", text);
}

static void prop_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    icons_init(kui_scale(ui));
    char text[FILE_PATH_MAX + 64];
    kui_column(ui, KUI_KEY("properties"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_WINDOW), .name = p.name) {
        kui_column(ui, KUI_KEY("page"), .width = KUI_GROW, .height = KUI_GROW,
                   .pad = { .left = PAD, .right = PAD, .top = PAD }) {
            kui_row(ui, KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(BIG_ICON),
                    .gap = 12, .align_y = KUI_CENTER) {
                kui_stack(ui, KUI_KEY("picture"), .width = KUI_FIXED(BIG_ICON),
                          .height = KUI_FIXED(BIG_ICON)) {
                    kui_image(ui, KUI_KEY("icon"), .image = icon_big(p.icon_id),
                              .width = KUI_FIXED(BIG_ICON), .height = KUI_FIXED(BIG_ICON));
                    if (p.is_shortcut)
                        shortcut_badge(ui, BIG_ICON);
                }
                kui_text(ui, p.name, KUI_KEY("name"), .font = KUI_FONT(KUI_F_SUBTITLE),
                         .width = KUI_GROW, .flags = KUI_CLIP);
            }
            kui_box(ui, .height = KUI_FIXED(10));
            line(ui, kui_key("line-1"));
            label_row(ui, kui_key("type"), "Type:", p.type);
            if (p.is_volume)
                label_row(ui, kui_key("opens"), "Opens at:", p.path);
            else if (!p.is_root)
                label_row(ui, kui_key("location"), "Location:", p.location);
            if (p.is_shortcut)
                label_row(ui, kui_key("target"), "Target:", p.target);
            sizes(ui);
            if (p.info.created > 0 || p.info.modified > 0) {
                line(ui, kui_key("line-2"));
                if (p.info.created > 0) {
                    format_date(p.info.created, text, sizeof text);
                    label_row(ui, kui_key("created"), "Created:", text);
                }
                if (p.info.modified > 0) {
                    format_date(p.info.modified, text, sizeof text);
                    label_row(ui, kui_key("modified"), "Modified:", text);
                }
            }
            line(ui, kui_key("line-3"));
            permissions(ui);
        }
        /* The buttons, in a footer of the sidebar's colour. */
        kui_box(ui, .width = KUI_GROW, .height = KUI_FIXED(1),
                .background = KUI_TOKEN(KUI_C_TOOLBAR_LINE));
        bool changed = p.can_edit && p.mode != p.saved_mode;
        kui_row(ui, KUI_KEY("footer"), .width = KUI_GROW, .height = KUI_FIXED(FOOTER_H - 1),
                .gap = 8, .align_x = KUI_END, .align_y = KUI_CENTER,
                .background = KUI_TOKEN(KUI_C_SIDEBAR), .pad = { .right = PAD }) {
            kui_button(ui, "OK", KUI_KEY("ok"), .variant = KUI_BUTTON_PRIMARY, .msg = PM_OK,
                       .width = KUI_FIXED(BUTTON_W), .height = KUI_FIXED(BUTTON_H),
                       .flags = changed ? KUI_PERSON_ONLY : 0);
            kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = PM_CANCEL,
                       .width = KUI_FIXED(BUTTON_W), .height = KUI_FIXED(BUTTON_H));
            kui_button(ui, "Apply", KUI_KEY("apply"), .msg = PM_APPLY,
                       .width = KUI_FIXED(BUTTON_W), .height = KUI_FIXED(BUTTON_H),
                       .flags = (changed ? 0 : KUI_DISABLED) | KUI_PERSON_ONLY);
        }
    }
}

/* The window's height for what it shows (the rows above, counted as the
 * view lays them out). */
static int32_t prop_height(void)
{
    int32_t h = PAD + BIG_ICON + 10 + 12 + LINE_H;     /* title, line, Type */
    if (!p.is_root)
        h += LINE_H;                                    /* Location / Opens at */
    if (p.is_shortcut)
        h += LINE_H;                                    /* Target */
    if (p.is_volume && p.have_fs)
        h += LINE_H * (4 + (p.fs.device[0] != '\0') + (p.serial != 0)) + 20;
    else if (!p.is_volume && !p.is_root)
        h += LINE_H * (p.is_folder ? 2 : 1);
    if (p.info.created > 0 || p.info.modified > 0)
        h += 12 + LINE_H * ((p.info.created > 0) + (p.info.modified > 0));
    h += 12 + LINE_H + 2 + LINE_H;                      /* line, title, owner */
    if (p.fat)
        h += LINE_H + 2;
    else
        h += LINE_H + 3 * (LINE_H + 1) + (p.is_folder ? LINE_H + 4 : 0) + 16 + 9;
    int32_t chars = (int32_t)strlen(p.note);
    h += 16 * (1 + chars / 64) + MESSAGE_H + 6;         /* the note (wrapped), the message */
    return h + FOOTER_H;
}

/* -------------------------------------------------------------- update -- */

/* Write the edited mode. True if it is now on the disk (or nothing to do). */
static bool apply(void)
{
    if (!p.can_edit || p.mode == p.saved_mode)
        return true;
    if (p.agent) {                      /* (kui refuses it first: KUI_PERSON_ONLY) */
        strlcpy(p.message, "Refused: changing permissions is the person's to do.",
                sizeof p.message);
        p.message_error = true;
        return false;
    }
    uint32_t wanted = p.mode;
    int err = file_chmod(p.path, wanted);
    if (err < 0) {
        snprintf(p.message, sizeof p.message, "The permissions couldn't be changed: %s.",
                 refusal(err));
        p.message_error = true;
        return false;
    }
    /* Read back what the file system really kept. */
    struct file_info fresh;
    if (file_stat(p.path, &fresh) == 0)
        p.info = fresh;
    p.mode = p.saved_mode = p.info.mode & FILE_MODE_BITS;
    if (p.mode == wanted || p.fat) {
        strlcpy(p.message, "Saved.", sizeof p.message);
        p.message_error = false;
    } else {
        char letters[10];
        mode_text(p.mode, letters);
        snprintf(p.message, sizeof p.message, "Saved, but this disk kept only part of it: "
                 "now %s.", letters);
        p.message_error = true;
    }
    return true;
}

static void edit(uint32_t bits_xor)
{
    if (!p.can_edit || p.agent)
        return;
    p.message[0] = '\0';
    p.mode ^= bits_xor;
}

/* Arrows move around the rwx grid (as before kui: Tab goes through all). */
static void grid_key(uint32_t key)
{
    kui_ui *ui = kui_app_ui(p.kapp);
    kui_id f = kui_focused(ui);
    for (int bit = 0; bit < 9; bit++) {
        if (properties_perm_id(bit) != f)
            continue;
        int r = bit / 3, c = bit % 3;
        if (key == KUI_KEY_LEFT) c = (c + 2) % 3;
        else if (key == KUI_KEY_RIGHT) c = (c + 1) % 3;
        else if (key == KUI_KEY_UP) r = (r + 2) % 3;
        else if (key == KUI_KEY_DOWN) r = (r + 1) % 3;
        else return;
        kui_focus_soon(ui, properties_perm_id(r * 3 + c));
        return;
    }
}

static void prop_update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    p.agent = m->source == KUI_SOURCE_AGENT;
    if (m->msg >= PM_PERM_0 && m->msg < PM_PERM_0 + 9) {
        edit(0400u >> (m->msg - PM_PERM_0));
        p.agent = false;
        return;
    }
    switch (m->msg) {
    case PM_KEYS:
        if (m->what != KUI_WHAT_KEY)
            break;
        if (m->value == KUI_KEY_ESCAPE ||
            ((m->last & KUI_MOD_CTRL) && m->value == 'w') ||
            ((m->last & KUI_MOD_ALT) && m->value == KUI_KEY_F4))
            kui_quit(a, 0);
        else if (m->value == KUI_KEY_ENTER && (m->last & (KUI_MOD_CTRL | KUI_MOD_ALT)) == 0) {
            if (apply())
                kui_quit(a, 0);
        } else {
            grid_key((uint32_t)m->value);
        }
        break;
    case PM_CLOSE:
    case PM_CANCEL:
        kui_quit(a, 0);
        break;
    case PM_OK:
        if (apply())
            kui_quit(a, 0);
        break;
    case PM_APPLY:
        apply();
        break;
    case PM_STICKY:
        edit(FILE_MODE_STICKY);
        break;
    case PM_READ_ONLY:
        /* FAT keeps one bit: any w means writable. */
        if (p.can_edit && !p.agent) {
            p.message[0] = '\0';
            if (p.mode & FILE_MODE_ALL_W)
                p.mode &= ~FILE_MODE_ALL_W;
            else
                p.mode |= FILE_MODE_OWNER_W;
        }
        break;
    case PM_COUNTED:
        p.counting = false;
        p.counted = m->value != -ECANCELED;
        p.count_task = 0;
        if (p.count_timer > 0)
            kui_timer_stop(a, p.count_timer);
        p.count_timer = 0;
        if (m->value < 0 && m->value != -ECANCELED)
            files_log("properties: counting %s stopped: %s", p.path, error_name((int)m->value));
        break;
    case PM_TICK:
        break;                          /* the view shows the numbers so far */
    default:
        break;
    }
    p.agent = false;
}

static int prop_setup(kui_app *a, void *user)
{
    (void)user;
    p.kapp = a;
    if (!p.counting)
        return 0;
    strlcpy(p.count.path, p.path, sizeof p.count.path);
    int id = kui_task_start(a, PM_COUNTED, count_work, &p.count);
    if (id < 0) {
        files_log("properties: can't count %s as a task: %s", p.path, error_name(id));
        p.counting = false;
        __atomic_store_n(&p.count.unreadable, 1, __ATOMIC_RELAXED);
        return 0;
    }
    p.count_task = id;
    int t = kui_timer_start(a, PM_TICK, TICK_MS, true);
    p.count_timer = t > 0 ? t : 0;
    return 0;
}

static struct kui_app_def prop_def(const char *title, int32_t height)
{
    static const char *const taskbar_icons[ICON_COUNT] = { "folder", "file", "image", "app",
                                                           "disk" };
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = title,
        .icon = taskbar_icons[p.icon_id < ICON_COUNT ? p.icon_id : ICON_FILE],
        .width = PROP_W, .height = height, .view = prop_view, .update = prop_update,
        .setup = prop_setup, .close_msg = PM_CLOSE, .keys_msg = PM_KEYS,
    };
}

/* --------------------------------------------------------------- scene -- */

/* The window for a made-up notes.txt of alice's (scene.c, the reference
 * pictures): nothing is read from the disk or the accounts. */
int properties_scene(struct gfx_surface *out)
{
    memset(&p, 0, sizeof p);
    memset(out, 0, sizeof *out);
    strlcpy(p.path, "/home/alice/notes.txt", sizeof p.path);
    strlcpy(p.name, "notes.txt", sizeof p.name);
    strlcpy(p.location, "/home/alice", sizeof p.location);
    type_text_for(KIND_TEXT, p.name, p.type, sizeof p.type);
    p.icon_id = icon_for_kind(KIND_TEXT);
    p.info.type = FILE_TYPE_FILE;
    p.info.size = 12697;
    p.info.uid = 1000;
    p.info.gid = 1000;
    p.info.created = 1796379120;        /* 2026-12-04 10:12 */
    p.info.modified = 1796379300;       /* 2026-12-04 10:15 */
    p.info.mode = 0644;
    p.mode = p.saved_mode = 0644;
    p.have_fs = true;
    strlcpy(p.fs.type, "ramfs", sizeof p.fs.type);
    strlcpy(p.owner, "alice", sizeof p.owner);
    strlcpy(p.group, "users", sizeof p.group);
    p.can_edit = true;
    strlcpy(p.note, "You own this, so you may change these.", sizeof p.note);
    int32_t height = prop_height();
    struct kui_app_def def = prop_def("notes.txt Properties", height);
    kui_app *a = NULL;
    int r = kui_app_create(&def, &a);
    if (r < 0)
        return r;
    if (gfx_surface_alloc(out, PROP_W, height) < 0) {
        kui_app_destroy(a);
        memset(out, 0, sizeof *out);
        return -ENOMEM;
    }
    r = kui_app_frame(a, PROP_W, height);
    if (r >= 0)
        r = kui_app_frame(a, PROP_W, height);
    if (r >= 0)
        kui_paint(kui_app_ui(a), out, true);
    kui_app_destroy(a);
    p.kapp = NULL;
    if (r < 0) {
        gfx_surface_free(out);
        memset(out, 0, sizeof *out);
        return r;
    }
    return 0;
}

/* The window's self-test (selftest.c): a real file's page, headless,
 * pressed by the person and by an agent. Returns the app (destroy it). */
int properties_open_headless(const char *path, kui_app **out)
{
    memset(&p, 0, sizeof p);
    *out = NULL;
    int err = load(path);
    if (err < 0)
        return err;
    struct kui_app_def def = prop_def("Properties", prop_height());
    err = kui_app_create(&def, out);
    if (err < 0)
        return err;
    err = kui_app_frame(*out, PROP_W, prop_height());
    if (err < 0) {
        kui_app_destroy(*out);
        *out = NULL;
    }
    return err;
}

uint32_t properties_mode(void)
{
    return p.mode;
}

const char *properties_message(void)
{
    return p.message;
}

bool properties_counting(void)
{
    return p.counting;
}

void properties_counts(uint32_t *files, uint32_t *folders)
{
    *files = __atomic_load_n(&p.count.files, __ATOMIC_RELAXED);
    *folders = __atomic_load_n(&p.count.folders, __ATOMIC_RELAXED);
}

/* ---------------------------------------------------------------- main -- */

int properties_main(const char *path)
{
    memset(&p, 0, sizeof p);
    int err = load(path);
    if (err < 0) {
        printf("files: %s: %s\n", path, error_name(err));
        return 1;
    }
    char title[WM_TITLE_MAX];
    snprintf(title, sizeof title, "%s Properties", p.name);
    struct kui_app_def def = prop_def(title, prop_height());
    int code = kui_run_app(&def);
    p.kapp = NULL;
    if (code < 0) {
        printf("files: can't open a window: %s\n", error_name(code));
        return 1;
    }
    return 0;
}
