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
 * NEVER WAITING ON A DISK
 * A USB stick or a slow disk may take a moment to answer SYS_FS_INFO, so
 * the folders are asked ONE PER STEP of the event loop (work()), into a
 * second list; only when all have answered does it replace the list on
 * the screen (and the page is drawn again only if a number changed). The
 * first scan shows a spinner; after that the numbers are refreshed every
 * REFRESH_MS while the page is shown, without one.
 *
 * KEEPING FILES ON THIS STICK
 * First on the page: whether the USB stick Kovalen started from can keep
 * the files, settings and accounts across restarts (an encrypted space
 * in a partition after its boot partitions: abi/disk.h, DISK_KEEP_*). The
 * button starts `keepfiles`, the same window root's login offers; "Ask at
 * login again" takes back "Don't ask again". Asked when the page opens and
 * whenever the volumes are looked at again (a cheap call). It works with
 * the normal boot entries: the kernel lets the stick's own space after its
 * boot partitions be written without usbdisk=rw (block.h, K171), so the
 * page never sends anyone to another boot entry; when the stick can't be
 * written after all, the kernel's reason is shown.
 *
 * DISKS
 * Volumes are what is ON the disks. The disks themselves - partitions,
 * formatting, checking - are the Disks app's: "Open Disks" starts it.
 */
#include "settingsapp.h"

#define MAX_VOLUMES 12
#define REFRESH_MS  3000

enum { ID_DISKS = 1, ID_KEEP, ID_KEEP_ASK_AGAIN };

struct volume {
    char           path[FILE_PATH_MAX];
    char           also[160];           /* other folders showing it        */
    struct fs_info info;
};

/* What is shown, and the scan in progress (filled step by step). */
static struct volume volumes[MAX_VOLUMES], scanning[MAX_VOLUMES];
static int volume_count, scan_count;
static bool scanned;                /* a scan has finished once            */
static int scan_dir = -1;           /* "/" being read, or -1               */
static bool scan_root_done;         /* "/" itself asked                    */
static bool scan_running;
static uint64_t next_scan;          /* when to refresh                     */
static struct disk_keep_info keep;  /* the boot stick (DISK_KEEP_INFO)     */
static bool keep_known, keep_root;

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
    memset(&info, 0, sizeof info);      /* compared whole when committing */
    if (fs_info(path, &info) < 0)
        return;
    info.type[sizeof info.type - 1] = '\0';
    info.label[sizeof info.label - 1] = '\0';
    for (int i = 0; i < scan_count; i++) {
        if (!same_volume(&scanning[i].info, &info))
            continue;
        size_t n = strlen(scanning[i].also);
        snprintf(scanning[i].also + n, sizeof scanning[i].also - n, "%s%s",
                 n > 0 ? ", " : "", path);
        return;
    }
    if (scan_count >= MAX_VOLUMES)
        return;
    struct volume *v = &scanning[scan_count++];
    memset(v, 0, sizeof *v);
    strlcpy(v->path, path, sizeof v->path);
    v->also[0] = '\0';
    v->info = info;
}

static void keep_look(void)
{
    struct disk_keep_info now;
    memset(&now, 0, sizeof now);
    bool known = disk_keep_info(&now, false) == 0;
    if (known != keep_known || memcmp(&now, &keep, sizeof now) != 0) {
        keep = now;
        keep_known = known;
        app_redraw();
    }
}

static void scan_start(void)
{
    if (scan_running)
        return;
    keep_look();
    scan_running = true;
    scan_count = 0;
    scan_root_done = false;
    scan_dir = -1;
    app_work_soon();
}

/* The scan is over: show its list - drawing again only if it differs. */
static void scan_finish(void)
{
    if (scan_dir >= 0)
        handle_close(scan_dir);
    scan_dir = -1;
    scan_running = false;
    bool changed = !scanned || scan_count != volume_count ||
                   memcmp(scanning, volumes, (size_t)scan_count * sizeof volumes[0]) != 0;
    memcpy(volumes, scanning, (size_t)scan_count * sizeof volumes[0]);
    volume_count = scan_count;
    scanned = true;
    next_scan = uptime_ms() + REFRESH_MS;
    if (changed)
        app_redraw();
}

/* One step: "/" itself, then one folder of it. */
static uint64_t work(uint64_t now)
{
    if (!scan_running)
        return UINT64_MAX;
    if (!scan_root_done) {
        add("/");
        scan_root_done = true;
        scan_dir = file_open("/", FILE_READ | FILE_DIRECTORY);
        if (scan_dir < 0) {
            scan_finish();
            return UINT64_MAX;
        }
        return now;
    }
    struct file_entry entry;
    for (;;) {
        int r = dir_read(scan_dir, &entry);
        if (r != 1) {
            scan_finish();
            return UINT64_MAX;
        }
        if (entry.type != FILE_TYPE_DIR)
            continue;               /* plain files cost nothing: go on */
        char path[FILE_PATH_MAX];
        snprintf(path, sizeof path, "/%s", entry.name);
        add(path);
        if (!scanned)
            app_animate();          /* the first scan's spinner        */
        return now;
    }
}

static void enter(void)
{
    struct account_entry me;
    keep_root = identity(&me) == 0 && me.uid == 0;
    scan_start();
}

/* Once a second while the page is shown: time for fresh numbers? (So
 * the refresh stops by itself when another page is chosen.) The redraw
 * comes from scan_finish, if anything changed. */
static bool tick(void)
{
    if (!scan_running && uptime_ms() >= next_scan)
        scan_start();
    return false;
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
    if (strncmp(type, "fat", 3) == 0)              /* fat32, fat16, fat12 */
        return strcmp(p, "/disk") == 0 ? "The disk" : "A disk";
    if (strcmp(p, "/home") == 0)
        return "Home folders";
    if (strcmp(p, "/config") == 0)
        return "Your settings";
    return "A volume";
}

/* The section about keeping files on the boot stick; returns the y below. */
static int32_t draw_keep(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    if (!keep_known)
        return y;
    y = draw_heading(s, x, y, w, "Keep files on this stick");
    char line[200], detail[200], size_text[32];
    const char *button = NULL;
    switch (keep.state) {
    case DISK_KEEP_FREE:
        format_size(keep.free_sectors * 512, size_text, sizeof size_text);
        snprintf(line, sizeof line, "Not kept: everything is gone when Kovalen restarts");
        snprintf(detail, sizeof detail, "%s free on %s after Kovalen's own partitions, for "
                 "an encrypted space", size_text, keep.disk);
        button = "Set up...";
        break;
    case DISK_KEEP_EXISTING:
        format_size(keep.existing_sectors * 512, size_text, sizeof size_text);
        snprintf(line, sizeof line, "%s", (keep.flags & DISK_KEEP_UNFINISHED)
                 ? "A setup was cut short" : "Not kept: everything is gone when Kovalen restarts");
        snprintf(detail, sizeof detail, "Use the existing partition: %s (%s, %s)", keep.device,
                 size_text, keep.existing_what);
        button = (keep.flags & DISK_KEEP_UNFINISHED) ? "Finish..." : "Use it...";
        break;
    case DISK_KEEP_DONE:
        snprintf(line, sizeof line, "Kept: files, settings and accounts stay on this stick");
        snprintf(detail, sizeof detail, "%s", keep.why);
        break;
    default:
        snprintf(line, sizeof line, "Files can't be kept on a stick here");
        snprintf(detail, sizeof detail, "%s", keep.why);
        break;
    }
    if ((keep.flags & DISK_KEEP_READ_ONLY) && button != NULL) {
        snprintf(detail, sizeof detail, "%s", keep.why);
        button = NULL;
    }
    if (keep.flags & DISK_KEEP_RUNNING)
        button = "Show...";
    bool ask_again = button != NULL && (keep.flags & DISK_KEEP_DECLINED);
    int32_t bw = button != NULL ? button_width(button) : 0;
    int32_t text_w = w - 2 * CARD_PAD - (bw > 0 ? bw + CARD_PAD : 0);
    int32_t detail_h = gfx_text_wrapped_height(fonts.small, detail, text_w);
    int32_t h = 34 + detail_h + 14 + (ask_again ? 40 : 0);
    if (h < 60)
        h = 60;
    struct gfx_rect card = gfx_rect_make(x, y, w, h);
    draw_card(s, card);
    gfx_draw_text_fit(s, fonts.normal, x + CARD_PAD, y + 12, line, text_w, COLOR_TEXT);
    gfx_draw_text_wrapped(s, fonts.small, gfx_rect_make(x + CARD_PAD, y + 31, text_w, detail_h),
                          detail, GFX_ALIGN_LEFT, COLOR_TEXT_3);
    if (button != NULL)
        ui_button(s, gfx_rect_make(x + w - CARD_PAD - bw, y + 15, bw, LOOK_BUTTON_H), ID_KEEP,
                  0, button, BUTTON_NORMAL, keep_root && !wm_standalone());
    if (ask_again) {
        int32_t aw = button_width("Ask at login again");
        gfx_draw_text_fit(s, fonts.small, x + CARD_PAD, y + h - 32,
                          "Root's login doesn't offer it (\"Don't ask again\")",
                          w - 3 * CARD_PAD - aw, COLOR_TEXT_3);
        ui_button(s, gfx_rect_make(x + w - CARD_PAD - aw, y + h - 40, aw, LOOK_BUTTON_H),
                  ID_KEEP_ASK_AGAIN, 0, "Ask at login again", BUTTON_NORMAL, keep_root);
    }
    anchor_add("Keep files on this stick", card);
    y += card.h + GAP_AFTER_CARD;
    if (!keep_root && button != NULL)
        y = draw_note(s, x, y, w, "Only root can set this up.");
    return y + GAP_SECTION;
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;

    y = draw_keep(s, x, y, w);
    y = draw_heading(s, x, y, w, "Volumes");
    if (!scanned) {
        /* The first scan: a spinner until every folder has answered. */
        struct gfx_rect card = gfx_rect_make(x, y, w, 60);
        draw_card(s, card);
        draw_spinner(s, (float)(x + CARD_PAD + 9), (float)(y + 30), 8.0f);
        gfx_draw_text(s, fonts.normal, x + CARD_PAD + 26, y + 21, "Looking at the volumes...",
                      COLOR_TEXT_2);
        app_animate();
        y += card.h + GAP_AFTER_CARD;
    }
    for (int i = 0; i < volume_count; i++) {
        const struct volume *v = &volumes[i];
        const struct fs_info *f = &v->info;
        int32_t h = f->total_bytes > 0 && !f->read_only ? 112 : 76;
        struct gfx_rect card = gfx_rect_make(x, y, w, h);
        draw_card(s, card);
        draw_category_icon(s, x + 16, y + 18, 36, ICON_STORAGE);
        anchor_add(describe(v), card);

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
        y += h + GAP_AFTER_CARD;
    }
    if (scanned && volume_count == 0) {
        draw_card(s, gfx_rect_make(x, y, w, ROW_H));
        draw_row(s, gfx_rect_make(x, y, w, ROW_H), "No volumes could be read", NULL, NULL);
        y += ROW_H + GAP_AFTER_CARD;
    }
    y = draw_note(s, x, y, w,
                  "What is in memory (a \"ramfs\" volume, such as /tmp) is gone when Kovalen "
                  "shuts down; a FAT32 disk keeps its files, and Windows and Linux can read "
                  "it too. In the Terminal: 'df' lists the volumes, 'sudo fsck' checks a "
                  "disk.") + GAP_SECTION;

    /* The disks themselves: the Disks app. */
    y = draw_heading(s, x, y, w, "Disks");
    int32_t bw = button_width("Open Disks");
    struct gfx_rect card = gfx_rect_make(x, y, w, 60);
    draw_card(s, card);
    gfx_draw_text_fit(s, fonts.normal, x + CARD_PAD, y + 12, "Partitions, formatting, checking",
                      w - 3 * CARD_PAD - bw, COLOR_TEXT);
    gfx_draw_text_fit(s, fonts.small, x + CARD_PAD, y + 31,
                      "The disks themselves, and what is on them", w - 3 * CARD_PAD - bw,
                      COLOR_TEXT_3);
    ui_button(s, gfx_rect_make(x + w - CARD_PAD - bw, y + 15, bw, LOOK_BUTTON_H), ID_DISKS, 0,
              "Open Disks", BUTTON_NORMAL, !wm_standalone());
    anchor_add("Open Disks", card);
    y += card.h + GAP_AFTER_CARD;
    return y - area.y;
}

static void activate(int id, int value)
{
    (void)value;
    if (id == ID_DISKS && app_launch("disks"))
        app_toast(false, "Disks is starting in a window of its own.");
    if (id == ID_KEEP && app_launch("keepfiles"))
        app_toast(false, "Keep your files: a window of its own is opening.");
    if (id == ID_KEEP_ASK_AGAIN) {
        int err = disk_keep_choose(DISK_KEEP_ASK_AGAIN);
        if (err < 0)
            app_toast(true, "Can't note that on the stick: %s.", error_name(err));
        else
            app_toast(false, "Root's next login offers it again.");
        keep_look();
    }
    app_redraw();
}

const struct page page_storage = {
    .name = "Storage",
    .key = "storage",
    .keywords = "Keep files on this stick|Persistence=Keep files on this stick|"
                "Encrypted homes=Keep files on this stick|Keep files=Keep files on this stick|"
                "Volumes|Free space=Volumes|FAT32=Volumes|df=Volumes|"
                "Memory disk=Volumes|tmp=Volumes|Open Disks|Partitions=Open Disks|"
                "Format=Open Disks|Disks=Open Disks",
    .icon = ICON_STORAGE,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
    .work = work,
};
