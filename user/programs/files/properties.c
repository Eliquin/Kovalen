/*
 * properties.c - the Properties window: `files --properties PATH`.
 *
 * WHAT IT SHOWS
 * Like Windows 7's Properties box, one page:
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
 * A folder's size is counted in the background of the event loop (it
 * may hold thousands of files, on a slow USB disk): the numbers grow as
 * it goes, and the window answers and can be closed all along. A volume
 * (a folder right under /) shows its file system, used and free space
 * instead. FAT32 keeps no owners and no rwx: only a "read-only" mark per
 * file, so there the grid becomes a single Read-only box.
 *
 * WHO MAY CHANGE WHAT
 * The kernel decides (vfs_chmod): only the file's owner or root, never on
 * a read-only volume. This window just doesn't offer what would be
 * refused, says why, and still reports the kernel's answer if it says no.
 * After a change the file is read back, so the boxes always show what
 * the disk really kept.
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
#define CHECK        16
#define COL_W        70
#define BUTTON_W     88
#define BUTTON_H     30
#define FOOTER_H     (BUTTON_H + 24)
#define MESSAGE_H    34         /* room kept for "Saved." / an error   */

/* Everything that can be clicked or focused. The first nine are the
 * rwx boxes: index i is mode bit 0400 >> i (owner r w x, group r w x,
 * others r w x). */
enum control {
    C_PERM_FIRST = 0, C_PERM_LAST = 8,
    C_STICKY, C_READ_ONLY, C_OK, C_CANCEL, C_APPLY, C_COUNT
};

static struct {
    struct wm_window *window;
    bool              quit, gone, focused;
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
    struct gfx_surface big_icon;
    uint32_t          big_icon_pixels[BIG_ICON * BIG_ICON];

    /* The folder count (not for volumes). */
    bool              counting, counted;
    unsigned          files, folders, unreadable;
    uint64_t          bytes;
    uint64_t          last_breath;

    /* Permissions. */
    char              owner[ACCOUNT_NAME_MAX + 16], group[ACCOUNT_NAME_MAX + 16];
    bool              fat;              /* only "read-only" is kept     */
    bool              can_edit;
    char              note[240];
    uint32_t          mode, saved_mode; /* FILE_MODE_BITS               */
    char              message[200];
    bool              message_error;

    /* Input. */
    struct gfx_rect   rect[C_COUNT];    /* empty: not shown             */
    int               focus, hover, pressed;
    bool              dirty;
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

static bool is_perm(int c)
{
    return c >= C_PERM_FIRST && c <= C_PERM_LAST;
}

static bool shown(int c)
{
    return !gfx_rect_empty(p.rect[c]);
}

static bool enabled(int c)
{
    if (!shown(c))
        return false;
    if (c == C_OK || c == C_CANCEL)
        return true;
    if (c == C_APPLY)
        return p.can_edit && p.mode != p.saved_mode;
    return p.can_edit;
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

static void load_big_icon(void)
{
    gfx_surface_init(&p.big_icon, p.big_icon_pixels, BIG_ICON, BIG_ICON, BIG_ICON);
    gfx_clear(&p.big_icon, 0);
    struct gfx_surface image;
    if (gfx_image_load(icon_file(p.icon_id), &image, NULL) == 0) {
        bool usable = image.width >= BIG_ICON && image.height >= BIG_ICON &&
                      image.width <= 512 && image.height <= 512;
        if (usable)
            icon_shrink(&p.big_icon, &image);
        gfx_surface_free(&image);
        if (usable)
            return;
    }
    /* No picture: the small icon (maybe a drawn stand-in), doubled. */
    const struct gfx_surface *small = icon(p.icon_id);
    gfx_blit_scaled(&p.big_icon, gfx_surface_rect(&p.big_icon), small, gfx_surface_rect(small),
                    GFX_SCALE_SMOOTH);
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
    }
    p.counting = p.is_folder && !p.is_volume && !p.is_root;
    p.mode = p.saved_mode = p.info.mode & FILE_MODE_BITS;
    find_account_names();
    decide_editing();
    load_big_icon();
    return 0;
}

/* ---------------------------------------------------- drawing + layout -- */

/*
 * One function both measures and draws (s == NULL: only measure), so the
 * window's height, what is drawn and where clicks land can never
 * disagree. It records each control's rectangle in p.rect. Returns the
 * height everything needs.
 */
static int32_t render(struct gfx_surface *s, int32_t width)
{
    for (int c = 0; c < C_COUNT; c++)
        p.rect[c] = gfx_rect_make(0, 0, 0, 0);
    const struct gfx_font *font = fonts.normal;
    int32_t text_dy = (LINE_H - font->line_height) / 2;
    int32_t x_value = PAD + LABEL_W, value_w = width - x_value - PAD;
    int32_t y = PAD;

    if (s != NULL) {
        gfx_reset_clip(s);
        gfx_clear(s, COLOR_CONTENT);
        gfx_blend(s, PAD, y, &p.big_icon, gfx_surface_rect(&p.big_icon), 255);
        gfx_draw_text_in(s, fonts.medium, gfx_rect_make(PAD + BIG_ICON + 12, y,
                                                      width - PAD * 2 - BIG_ICON - 12, BIG_ICON),
                         p.name, GFX_ALIGN_LEFT, COLOR_TEXT);
    }
    y += BIG_ICON + 10;

#define SEPARATOR()                                                                      \
    do {                                                                                 \
        if (s != NULL)                                                                   \
            gfx_draw_hline(s, PAD, y + 5, width - 2 * PAD, COLOR_SEPARATOR);             \
        y += 12;                                                                         \
    } while (0)
#define ROW(label, value)                                                                \
    do {                                                                                 \
        if (s != NULL) {                                                                 \
            gfx_draw_text(s, font, PAD, y + text_dy, (label), COLOR_GREY_TEXT);          \
            gfx_draw_text_fit(s, font, x_value, y + text_dy, (value), value_w, COLOR_TEXT); \
        }                                                                                \
        y += LINE_H;                                                                     \
    } while (0)

    char text[FILE_PATH_MAX + 64], more[64];
    SEPARATOR();
    ROW("Type:", p.type);
    if (p.is_volume)
        ROW("Opens at:", p.path);
    else if (!p.is_root)
        ROW("Location:", p.location);
    if (p.is_volume || p.is_root) {
        if (p.have_fs && !p.is_root) {
            if (p.fs.device[0] != '\0')
                ROW("Disk:", p.fs.device);
            if (p.serial != 0) {            /* what a rule in disks.conf names */
                snprintf(text, sizeof text, "%04X-%04X", (unsigned)(p.serial >> 16),
                         (unsigned)(p.serial & 0xffff));
                ROW("Serial number:", text);
            }
            snprintf(text, sizeof text, "%s%s", p.fs.type, p.fs.read_only ? ", read-only" : "");
            ROW("File system:", text);
            uint64_t used = p.fs.total_bytes > p.fs.free_bytes
                                ? p.fs.total_bytes - p.fs.free_bytes : 0;
            size_text(used, text, sizeof text);
            ROW("Used space:", text);
            size_text(p.fs.free_bytes, text, sizeof text);
            ROW("Free space:", text);
            size_text(p.fs.total_bytes, text, sizeof text);
            ROW("Capacity:", text);
            /* The same slim bar as the sidebar's: accent, orange
             * then red as it fills; grey when read-only. */
            if (s != NULL && p.fs.total_bytes > 0) {
                draw_volume_bar(s, gfx_rect_make(x_value, y + 4, value_w, 6), &p.fs);
            }
            y += 20;
        }
    } else if (!p.is_folder) {
        size_text(p.info.size, text, sizeof text);
        ROW("Size:", text);
    } else {
        size_text(p.bytes, text, sizeof text);
        if (p.counting)
            append(text, "  (counting...)", sizeof text);
        ROW("Size:", text);
        char files[32], folders[32];
        with_commas(p.files, files, sizeof files);
        with_commas(p.folders, folders, sizeof folders);
        snprintf(text, sizeof text, "%s file%s, %s folder%s", files, p.files == 1 ? "" : "s",
                 folders, p.folders == 1 ? "" : "s");
        if (p.unreadable > 0) {
            snprintf(more, sizeof more, "; %u couldn't be read", p.unreadable);
            append(text, more, sizeof text);
        }
        ROW("Contains:", text);
    }

    if (p.info.created > 0 || p.info.modified > 0) {
        SEPARATOR();
        if (p.info.created > 0) {
            format_date(p.info.created, text, sizeof text);
            ROW("Created:", text);
        }
        if (p.info.modified > 0) {
            format_date(p.info.modified, text, sizeof text);
            ROW("Modified:", text);
        }
    }

    /* ---- permissions ---- */
    SEPARATOR();
    if (s != NULL)
        gfx_draw_text(s, fonts.bold, PAD, y + text_dy, "Permissions", COLOR_TEXT);
    y += LINE_H + 2;
    if (p.fat) {
        ROW("Owner:", "the disk's owner (FAT32 keeps none per file)");
    } else {
        snprintf(text, sizeof text, "%s        Group: %s", p.owner, p.group);
        ROW("Owner:", text);
    }

    if (p.fat) {
        p.rect[C_READ_ONLY] = gfx_rect_make(PAD, y, width - 2 * PAD, LINE_H);
        y += LINE_H + 2;
    } else {
        static const char *const file_columns[3] = { "Read", "Write", "Run" };
        static const char *const folder_columns[3] = { "List", "Change", "Enter" };
        static const char *const rows[3] = { "Owner", "Group", "Everyone else" };
        const char *const *columns = p.is_folder ? folder_columns : file_columns;
        if (s != NULL)
            for (int c = 0; c < 3; c++)
                gfx_draw_text_in(s, font, gfx_rect_make(x_value + c * COL_W, y, COL_W, LINE_H),
                                 columns[c], GFX_ALIGN_CENTER, COLOR_GREY_TEXT);
        y += LINE_H;
        for (int r = 0; r < 3; r++) {
            if (s != NULL)
                gfx_draw_text(s, font, PAD + 8, y + text_dy, rows[r], COLOR_TEXT);
            for (int c = 0; c < 3; c++)
                p.rect[r * 3 + c] = gfx_rect_make(x_value + c * COL_W, y, COL_W, LINE_H);
            y += LINE_H + 1;
        }
        if (p.is_folder) {
            p.rect[C_STICKY] = gfx_rect_make(PAD, y + 2, width - 2 * PAD, LINE_H);
            y += LINE_H + 4;
        }
        char letters[10];
        mode_text(p.mode, letters);
        snprintf(text, sizeof text, "As text: %s      As a number: %o%s", letters,
                 p.mode & 0777u, (p.mode & FILE_MODE_STICKY) ? " (+ sticky)" : "");
        if (s != NULL)
            gfx_draw_text(s, fonts.small, PAD, y + 3, text, COLOR_GREY_TEXT);
        y += fonts.small->line_height + 8;
    }

    /* Why (not) - and what the last Apply did. */
    struct gfx_rect note = gfx_rect_make(PAD, y, width - 2 * PAD, 0);
    note.h = gfx_text_wrapped_height(fonts.small, p.note, note.w);
    if (s != NULL)
        gfx_draw_text_wrapped(s, fonts.small, note, p.note, GFX_ALIGN_LEFT, COLOR_GREY_TEXT);
    y += note.h + 6;
    if (s != NULL && p.message[0] != '\0')
        gfx_draw_text_wrapped(s, fonts.small, gfx_rect_make(PAD, y, width - 2 * PAD, MESSAGE_H),
                              p.message, GFX_ALIGN_LEFT,
                              p.message_error ? COLOR_ERROR : COLOR_GOOD);
    y += MESSAGE_H;

    /* ---- the buttons, in a grey footer ---- */
    int32_t footer_y = y;
    if (s != NULL) {
        int32_t bottom = s->height > footer_y + FOOTER_H ? s->height : footer_y + FOOTER_H;
        gfx_fill_rect(s, gfx_rect_make(0, footer_y, width, bottom - footer_y), COLOR_SIDEBAR);
        gfx_draw_hline(s, 0, footer_y, width, COLOR_LINE);
    }
    int32_t bx = width - PAD - 3 * BUTTON_W - 2 * 8;
    p.rect[C_OK] = gfx_rect_make(bx, footer_y + 12, BUTTON_W, BUTTON_H);
    p.rect[C_CANCEL] = gfx_rect_make(bx + BUTTON_W + 8, footer_y + 12, BUTTON_W, BUTTON_H);
    p.rect[C_APPLY] = gfx_rect_make(bx + 2 * (BUTTON_W + 8), footer_y + 12, BUTTON_W, BUTTON_H);
    y += FOOTER_H;
#undef ROW
#undef SEPARATOR
    return y;
}

/* Draw the controls over what render() drew. */
static void draw_controls(struct gfx_surface *s)
{
    for (int c = 0; c < C_COUNT; c++) {
        if (!shown(c))
            continue;
        struct gfx_rect r = p.rect[c];
        bool focus = p.focused && p.focus == c;
        if (c == C_OK || c == C_CANCEL || c == C_APPLY) {
            static const char *const labels[] = { "OK", "Cancel", "Apply" };
            draw_button(s, r, labels[c - C_OK], p.hover == c && enabled(c),
                        p.pressed == c && p.hover == c, focus || (c == C_OK && p.focus < C_OK),
                        enabled(c));
            continue;
        }
        struct gfx_rect box;
        bool checked;
        const char *label = NULL;
        if (is_perm(c)) {
            box = gfx_rect_make(r.x + (r.w - CHECK) / 2, r.y + (r.h - CHECK) / 2, CHECK, CHECK);
            checked = (p.mode & (0400u >> c)) != 0;
        } else {
            box = gfx_rect_make(r.x, r.y + (r.h - CHECK) / 2, CHECK, CHECK);
            if (c == C_STICKY) {
                checked = (p.mode & FILE_MODE_STICKY) != 0;
                label = "Only owners may delete or rename what's inside (sticky)";
            } else {
                checked = (p.mode & FILE_MODE_ALL_W) == 0;
                label = "Read-only (nobody can change it)";
            }
            gfx_draw_text_fit(s, fonts.normal, box.x + CHECK + 8,
                              r.y + (r.h - fonts.normal->line_height) / 2, label,
                              r.w - CHECK - 8, enabled(c) ? COLOR_TEXT : COLOR_DISABLED);
        }
        draw_check_box(s, box, checked, enabled(c), enabled(c) && p.hover == c);
        if (focus) {
            struct gfx_rect ring = label != NULL
                ? gfx_rect_make(box.x - 2, r.y + 1,
                                CHECK + 12 + gfx_text_width(fonts.normal, label), r.h - 2)
                : gfx_rect_inset(box, 3);
            gfx_draw_round_rect(s, ring, 4, 1, COLOR_ACCENT);
        }
    }
}

static void redraw(void)
{
    if (p.window == NULL)
        return;
    struct gfx_surface *s = wm_window_surface(p.window);
    render(s, s->width);
    draw_controls(s);
    wm_window_present(p.window, NULL, 0);
    p.dirty = false;
}

/* ------------------------------------------------------------- actions -- */

/* Write the edited mode. True if it is now on the disk (or nothing to do). */
static bool apply(void)
{
    if (!p.can_edit || p.mode == p.saved_mode)
        return true;
    uint32_t wanted = p.mode;
    int err = file_chmod(p.path, wanted);
    if (err < 0) {
        snprintf(p.message, sizeof p.message, "The permissions couldn't be changed: %s.",
                 refusal(err));
        p.message_error = true;
        p.dirty = true;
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
    p.dirty = true;
    return true;
}

static void activate(int c)
{
    if (!enabled(c))
        return;
    p.message[0] = '\0';
    if (is_perm(c)) {
        p.mode ^= 0400u >> c;
    } else if (c == C_STICKY) {
        p.mode ^= FILE_MODE_STICKY;
    } else if (c == C_READ_ONLY) {
        /* FAT keeps one bit: any w means writable. */
        if (p.mode & FILE_MODE_ALL_W)
            p.mode &= ~FILE_MODE_ALL_W;
        else
            p.mode |= FILE_MODE_OWNER_W;
    } else if (c == C_OK) {
        if (apply())
            p.quit = true;
    } else if (c == C_CANCEL) {
        p.quit = true;
    } else if (c == C_APPLY) {
        apply();
    }
    p.dirty = true;
}

/* The next control Tab goes to, in `direction` (+1 / -1). */
static void move_focus(int direction)
{
    int c = p.focus;
    for (int tries = 0; tries < C_COUNT; tries++) {
        c = (c + direction + C_COUNT) % C_COUNT;
        if (enabled(c)) {
            p.focus = c;
            p.dirty = true;
            return;
        }
    }
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0, alt = (e->modifiers & MOD_LEFT_ALT) != 0;
    if ((alt && e->key == KEY_F4) || (ctrl && e->key == KEY_W)) {
        p.quit = true;
        return;
    }
    switch (e->key) {
    case KEY_TAB:
        move_focus((e->modifiers & MOD_SHIFT) ? -1 : 1);
        return;
    case KEY_ESCAPE:
        p.quit = true;
        return;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        activate(p.focus == C_CANCEL || p.focus == C_APPLY ? p.focus : C_OK);
        return;
    case KEY_SPACE:
        activate(p.focus);
        return;
    case KEY_LEFT: case KEY_RIGHT: case KEY_UP: case KEY_DOWN:
        /* Arrows move around the rwx grid. */
        if (is_perm(p.focus)) {
            int r = p.focus / 3, c = p.focus % 3;
            if (e->key == KEY_LEFT) c = (c + 2) % 3;
            if (e->key == KEY_RIGHT) c = (c + 1) % 3;
            if (e->key == KEY_UP) r = (r + 2) % 3;
            if (e->key == KEY_DOWN) r = (r + 1) % 3;
            p.focus = r * 3 + c;
            p.dirty = true;
        }
        return;
    default:
        return;
    }
}

static int control_at(int32_t x, int32_t y)
{
    for (int c = 0; c < C_COUNT; c++)
        if (shown(c) && gfx_rect_contains(p.rect[c], x, y))
            return c;
    return -1;
}

static void on_pointer(const struct input_event *e)
{
    int hit = control_at(e->x, e->y);
    if (hit >= 0 && !enabled(hit))
        hit = -1;
    if (hit != p.hover) {
        p.hover = hit;
        p.dirty = true;
    }
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (down) {
        p.pressed = hit;
        if (hit >= 0)
            p.focus = hit;
        p.dirty = true;
    } else if (up) {
        int was = p.pressed;
        p.pressed = -1;
        p.dirty = true;
        if (was >= 0 && was == hit)
            activate(hit);
    }
}

/* Handle what is queued (waiting up to `timeout` for the first), then
 * repaint if anything changed. */
static void pump(uint64_t timeout)
{
    struct wm_event e;
    int r = wm_wait_event(&e, timeout);
    while (r == 1 && !p.quit) {
        switch (e.type) {
        case WM_EVENT_KEY:     on_key(&e.input); break;
        case WM_EVENT_POINTER: on_pointer(&e.input); break;
        case WM_EVENT_CLOSE:   p.quit = true; break;
        case WM_EVENT_GONE:    p.quit = p.gone = true; break;
        case WM_EVENT_TRAY:    break;          /* no tray icons */
        case WM_EVENT_FRAME:   break;          /* never asks for frames */
        case WM_EVENT_WINDOW_LIST: break;      /* nor watches the windows */
        case WM_EVENT_ATTENTION: break;        /* only for the secure screen */
        case WM_EVENT_TRAY_MENU: break;        /* no tray menus */
        case WM_EVENT_SUMMON:  break;          /* only Search is summoned */
        case WM_EVENT_DRAG_ENTER:            /* takes no drops: not answering */
        case WM_EVENT_DRAG_OVER:             /* refuses them (protocol.h)     */
        case WM_EVENT_DRAG_LEAVE:
        case WM_EVENT_DROP:
        case WM_EVENT_DRAG_DONE: break;     /* and starts no drags */
        case WM_EVENT_CHOSEN:        /* we ask for no files (wm_choose) */
        case WM_EVENT_SAVED:
        case WM_EVENT_SETTINGS: break;      /* not on kui yet (K483) */
        case WM_EVENT_FOCUS:   p.focused = e.on; p.dirty = true; break;
        case WM_EVENT_RESIZE:
        case WM_EVENT_VISIBLE: p.dirty = true; break;
        }
        r = wm_wait_event(&e, 0);
    }
    if (r < 0)
        p.quit = p.gone = true;
    if (p.dirty && !p.quit)
        redraw();
}

/* ------------------------------------------------------------ counting -- */

/* Let the window answer now and then while counting. False: stop. */
static bool breathe(void)
{
    uint64_t now = uptime_ms();
    if (now - p.last_breath >= PROGRESS_INTERVAL_MS) {
        p.last_breath = now;
        p.dirty = true;                 /* the numbers grew */
        pump(0);
    }
    return !p.quit;
}

/* Add up everything below folder `path`. Unlike tree_count (made for
 * copying, where an unreadable folder must stop everything), a folder
 * that can't be read is counted and skipped: the rest still adds up. */
static void count_folder(const char *path, int depth)
{
    if (!breathe())
        return;
    struct listing l;
    if (depth > 64 || listing_load(&l, path) < 0) {
        p.unreadable++;
        return;
    }
    for (size_t i = 0; i < l.count && !p.quit; i++) {
        const struct item *it = &l.items[i];
        if (it->kind != KIND_FOLDER) {
            p.files++;
            p.bytes += it->size;
            continue;
        }
        p.folders++;
        char child[FILE_PATH_MAX];
        if (path_join(path, item_name(&l, it), child) < 0)
            p.unreadable++;
        else
            count_folder(child, depth + 1);
    }
    listing_free(&l);
}

/* --------------------------------------------------------------- scene -- */

/* The window for a made-up notes.txt of alice's (scene.c, the reference
 * pictures): nothing is read from the disk or the accounts. */
int properties_scene(struct gfx_surface *out)
{
    memset(&p, 0, sizeof p);
    memset(out, 0, sizeof *out);
    p.hover = p.pressed = -1;
    p.focus = C_OK;
    p.focused = true;
    ui_init();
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
    load_big_icon();
    int32_t height = render(NULL, PROP_W);
    if (gfx_surface_alloc(out, PROP_W, height) < 0) {
        memset(out, 0, sizeof *out);
        return -ENOMEM;
    }
    render(out, out->width);
    draw_controls(out);
    return 0;
}

/* ---------------------------------------------------------------- main -- */

int properties_main(const char *path)
{
    memset(&p, 0, sizeof p);
    p.hover = p.pressed = -1;
    p.focus = C_OK;
    p.focused = true;
    ui_init();
    int err = load(path);
    if (err < 0) {
        printf("files: %s: %s\n", path, error_name(err));
        return 1;
    }
    char title[WM_TITLE_MAX];
    snprintf(title, sizeof title, "%s Properties", p.name);
    int32_t height = render(NULL, PROP_W);
    static const char *const taskbar_icons[ICON_COUNT] = { "folder", "file", "image", "app",
                                                           "disk" };
    p.window = wm_window_open(title, PROP_W, height, 0, taskbar_icons[p.icon_id], &err);
    if (p.window == NULL) {
        printf("files: can't open a window: %s\n", error_name(err));
        return 1;
    }
    redraw();
    if (p.counting) {
        count_folder(p.path, 0);
        p.counting = false;
        p.counted = true;
        p.dirty = true;
    }
    while (!p.quit)
        pump(p.dirty ? 0 : TIMEOUT_FOREVER);
    if (p.window != NULL)
        wm_window_close(p.window);
    return 0;
}
