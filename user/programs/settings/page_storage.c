/*
 * page_storage.c - Storage: the volumes, how full each one is.
 *
 * The kernel has no "list the mounts" call for programs, but every mount
 * point is a folder of / (as Files' places pane knows, files/main.c), and
 * SYS_FS_INFO ("statfs") describes the volume a path is on: its type,
 * label, size, free space, whether it is read-only. So the volumes are
 * found by asking about / and each folder in it.
 *
 * Some folders are not volumes of their own but show part of another one
 * (a "bind mount": /home and /config are folders on the system disk). They
 * answer with that volume's numbers, so folders whose answers are the
 * same are shown as ONE volume, "also at /home, /config". The volumes
 * kept in memory (ramfs: / itself and /tmp) all share the same RAM, so
 * they answer alike and are shown together too.
 *
 * The numbers are read again every few seconds while the page is shown.
 */
#include "settingsapp.h"

#define MAX_VOLUMES 12
#define REFRESH_TICKS 3

struct volume {
    char           path[FILE_PATH_MAX];
    char           also[160];           /* other folders showing it        */
    struct fs_info info;
};

static struct volume volumes[MAX_VOLUMES];
static int volume_count;
static int ticks;

static bool same_volume(const struct fs_info *a, const struct fs_info *b)
{
    /* Every ramfs takes from the same RAM; their counts can differ by a
       few blocks a moment apart, so the type alone says they are one. */
    if (strcmp(a->type, "ramfs") == 0 && strcmp(b->type, "ramfs") == 0)
        return true;
    return strcmp(a->type, b->type) == 0 && strcmp(a->label, b->label) == 0 &&
           a->total_bytes == b->total_bytes && a->free_bytes == b->free_bytes &&
           a->block_size == b->block_size && a->read_only == b->read_only;
}

static void add(const char *path)
{
    struct fs_info info;
    if (fs_info(path, &info) < 0)
        return;
    info.type[sizeof info.type - 1] = '\0';
    info.label[sizeof info.label - 1] = '\0';
    for (int i = 0; i < volume_count; i++) {
        if (!same_volume(&volumes[i].info, &info))
            continue;
        size_t n = strlen(volumes[i].also);
        snprintf(volumes[i].also + n, sizeof volumes[i].also - n, "%s%s", n > 0 ? ", " : "",
                 path);
        return;
    }
    if (volume_count >= MAX_VOLUMES)
        return;
    struct volume *v = &volumes[volume_count++];
    strlcpy(v->path, path, sizeof v->path);
    v->also[0] = '\0';
    v->info = info;
}

static void scan(void)
{
    volume_count = 0;
    add("/");
    int dir = file_open("/", FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return;
    struct file_entry entry;
    while (dir_read(dir, &entry) == 1) {
        if (entry.type != FILE_TYPE_DIR)
            continue;
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, "/%s", entry.name);
        add(path);
    }
    handle_close(dir);
}

static void enter(void)
{
    scan();
    ticks = 0;
}

static bool tick(void)
{
    if (++ticks < REFRESH_TICKS)
        return false;
    ticks = 0;
    scan();
    return true;
}

/* What a volume is, in words. */
static const char *describe(const struct volume *v)
{
    const char *p = v->path, *type = v->info.type;
    if (strcmp(type, "ramfs") == 0)
        return "Memory: folders and temporary files";
    if (strcmp(p, "/bin") == 0)
        return "Programs";
    if (strcmp(p, "/res") == 0)
        return "Pictures and default settings";
    if (strcmp(type, "fat32") == 0)
        return strcmp(p, "/disk") == 0 ? "The disk" : "A disk";
    if (strcmp(p, "/home") == 0)
        return "Home folders";
    if (strcmp(p, "/config") == 0)
        return "Your settings";
    return "A volume";
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;

    for (int i = 0; i < volume_count; i++) {
        const struct volume *v = &volumes[i];
        const struct fs_info *f = &v->info;
        int32_t h = f->total_bytes > 0 && !f->read_only ? 112 : 76;
        struct gfx_rect card = gfx_rect_make(x, y, w, h);
        draw_card(s, card);
        draw_category_icon(s, x + 16, y + 18, 36, ICON_STORAGE);

        char title[FILE_PATH_MAX + 64];
        snprintf(title, sizeof title, "%s", describe(v));
        int32_t tx = x + 66, tw = w - 82;
        gfx_draw_text_fit(s, fonts.bold, tx, y + 16, title, tw, COLOR_TEXT);
        char detail[320];
        size_t n = (size_t)snprintf(detail, sizeof detail, "%s \xC2\xB7 %s", v->path, f->type);
        if (f->label[0] != '\0')
            n += (size_t)snprintf(detail + n, sizeof detail - n, " \xC2\xB7 \"%s\"", f->label);
        if (f->read_only)
            n += (size_t)snprintf(detail + n, sizeof detail - n, " \xC2\xB7 read-only");
        if (v->also[0] != '\0')
            snprintf(detail + n, sizeof detail - n, " \xC2\xB7 also at %s", v->also);
        gfx_draw_text_fit(s, fonts.small, tx, y + 16 + fonts.bold->line_height + 2, detail, tw,
                          COLOR_TEXT_3);

        char size_text[32], used_text[32], free_text[32], line[96];
        format_size(f->total_bytes, size_text, sizeof size_text);
        if (f->read_only || f->total_bytes == 0) {
            snprintf(line, sizeof line, f->total_bytes > 0 ? "%s, nothing can be added"
                                                           : "Its size isn't known",
                     size_text);
            gfx_draw_text_fit(s, fonts.normal, tx, y + 50, line, tw, COLOR_TEXT_2);
        } else {
            uint32_t permille = usage_permille(f->total_bytes, f->free_bytes);
            draw_usage_bar(s, gfx_rect_make(tx, y + 56, tw, 10), permille);
            format_size(f->total_bytes - (f->free_bytes > f->total_bytes ? f->total_bytes
                                                                          : f->free_bytes),
                        used_text, sizeof used_text);
            format_size(f->free_bytes, free_text, sizeof free_text);
            snprintf(line, sizeof line, "%s used of %s", used_text, size_text);
            gfx_draw_text_fit(s, fonts.normal, tx, y + 76, line, tw / 2, COLOR_TEXT_2);
            snprintf(line, sizeof line, "%s free", free_text);
            gfx_draw_text_in(s, fonts.bold, gfx_rect_make(tx + tw / 2, y + 76, tw / 2, 18), line,
                             GFX_ALIGN_RIGHT, COLOR_TEXT);
        }
        y += h + 12;
    }
    if (volume_count == 0) {
        draw_card(s, gfx_rect_make(x, y, w, ROW_H));
        draw_row(s, gfx_rect_make(x, y, w, ROW_H), "No volumes could be read", NULL, NULL);
        y += ROW_H + 12;
    }
    y = draw_note(s, x, y, w,
                  "What is in memory (a \"ramfs\" volume, such as /tmp) is gone when LearnOS "
                  "shuts down; a FAT32 disk keeps its files, and Windows and Linux can read "
                  "it too. In the Terminal: 'df' lists the volumes, 'sudo fsck' checks a "
                  "disk.");
    return y - area.y;
}

static void activate(int id, int value)
{
    (void)id;
    (void)value;
}

const struct page page_storage = {
    .name = "Storage",
    .keywords = "Disk|Volumes|Free space|FAT32|df|Memory disk|tmp",
    .icon = ICON_STORAGE,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
};
