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
 * the screen (kui repaints only what changed). The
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
 * COPYING AND MOVING (TR4; owner, 26 December 2026)
 * What a paste or drop does when a name is taken, for Files and the
 * desktop ([files] name_clash, system_prefs.h): ask (the clashing files
 * wait in Transfers, the rest are copied) or rename ("name (2)" at once).
 * Verify copies ([files] verify_copies, TR6): each copy is read back and
 * compared with the original (moves always are; the owner's TR5 choice).
 * Notify me when all transfers are done ([files] notify_done, K821; off:
 * "nothing pops up while you are away"): the desktop's notification once
 * the last of the person's transfers has ended, saying how they ended.
 *
 * DISKS
 * Volumes are what is ON the disks. The disks themselves - partitions,
 * formatting, checking - are the Disks app's: "Open Disks" starts it.
 */
#include "settingsapp.h"

#define MAX_VOLUMES 12
#define REFRESH_MS  3000

enum { ID_DISKS = 1, ID_KEEP, ID_KEEP_ASK_AGAIN, ID_NAME_CLASH, ID_VERIFY_COPIES,
       ID_NOTIFY_DONE };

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

/* The scan is over: show its list (kui's diff repaints only what moved). */
static void scan_finish(void)
{
    if (scan_dir >= 0)
        handle_close(scan_dir);
    scan_dir = -1;
    scan_running = false;
    memcpy(volumes, scanning, (size_t)scan_count * sizeof volumes[0]);
    volume_count = scan_count;
    scanned = true;
    next_scan = uptime_ms() + REFRESH_MS;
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
 * comes from scan_finish. */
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

/* The section about keeping files on the boot stick. */
static void view_keep(kui_ui *ui)
{
    if (!keep_known)
        return;
    part_heading(ui, "Keep files on this stick");
    char line[200], detail[200], size_text[32];
    const char *button = NULL;
    switch (keep.state) {
    case DISK_KEEP_FREE:
        size_words(keep.free_sectors * 512, size_text, sizeof size_text);
        strlcpy(line, "Not kept: everything is gone when Kovalen restarts", sizeof line);
        snprintf(detail, sizeof detail, "%s free on %.*s after Kovalen's own partitions, for "
                 "an encrypted space", size_text, (int)sizeof keep.disk, keep.disk);
        button = "Set up...";
        break;
    case DISK_KEEP_EXISTING:
        size_words(keep.existing_sectors * 512, size_text, sizeof size_text);
        strlcpy(line, (keep.flags & DISK_KEEP_UNFINISHED)
                ? "A setup was cut short" : "Not kept: everything is gone when Kovalen restarts",
                sizeof line);
        snprintf(detail, sizeof detail, "Use the existing partition: %.*s (%s, %.*s)",
                 (int)sizeof keep.device, keep.device, size_text,
                 (int)sizeof keep.existing_what, keep.existing_what);
        button = (keep.flags & DISK_KEEP_UNFINISHED) ? "Finish..." : "Use it...";
        break;
    case DISK_KEEP_DONE:
        strlcpy(line, "Kept: files, settings and accounts stay on this stick", sizeof line);
        snprintf(detail, sizeof detail, "%.*s", (int)sizeof keep.why, keep.why);
        break;
    default:
        strlcpy(line, "Files can't be kept on a stick here", sizeof line);
        snprintf(detail, sizeof detail, "%.*s", (int)sizeof keep.why, keep.why);
        break;
    }
    if ((keep.flags & DISK_KEEP_READ_ONLY) && button != NULL) {
        snprintf(detail, sizeof detail, "%.*s", (int)sizeof keep.why, keep.why);
        button = NULL;
    }
    if (keep.flags & DISK_KEEP_RUNNING)
        button = "Show...";
    bool ask_again = button != NULL && (keep.flags & DISK_KEEP_DECLINED);

    part_card_open(ui, "keep");
    /* K539: run as administrator (a root task), Keep your files can't be
     * started from here - the kernel would refuse it; said so. */
    if (button != NULL && app_root_task())
        snprintf(detail, sizeof detail, "Keep your files is " ROOT_TASK_NOT_HERE);
    if (button != NULL)
        part_action(ui, line, detail, button, ID_KEEP, 0, PART_NORMAL,
                    keep_root && !wm_standalone() && !app_root_task());
    else
        part_value(ui, line, detail, NULL);
    if (ask_again) {
        part_line(ui);
        part_action(ui, "Ask at login again", "Root's login doesn't offer it (\"Don't ask "
                    "again\")", "Ask Again", ID_KEEP_ASK_AGAIN, 0, PART_NORMAL, keep_root);
    }
    part_close(ui);
    if (!keep_root && button != NULL)
        part_note(ui, "Only root can set this up.");
}

/* A volume's card: what it is, where, how full. */
static void view_volume(kui_ui *ui, const struct volume *v)
{
    const struct fs_info *f = &v->info;
    char detail[320];
    size_t n = (size_t)snprintf(detail, sizeof detail, "%s, %s", v->path, f->type);
    if (f->label[0] != '\0' && n < sizeof detail)
        n += (size_t)snprintf(detail + n, sizeof detail - n, ", \"%s\"", f->label);
    if (f->read_only && n < sizeof detail)
        n += (size_t)snprintf(detail + n, sizeof detail - n, ", read-only");
    if (v->also[0] != '\0' && n < sizeof detail)
        snprintf(detail + n, sizeof detail - n, ". Also at %s", v->also);

    char size_text[32], used_text[32], free_text[32], value[64], line[96];
    size_words(f->total_bytes, size_text, sizeof size_text);
    part_card_open(ui, v->path);
    if (f->read_only || f->total_bytes == 0) {
        snprintf(value, sizeof value, f->total_bytes > 0 ? "%s, nothing can be added"
                                                         : "Size not known", size_text);
        part_value(ui, describe(v), detail, value);
    } else {
        uint64_t free = f->free_bytes > f->total_bytes ? f->total_bytes : f->free_bytes;
        size_words(f->total_bytes - free, used_text, sizeof used_text);
        size_words(free, free_text, sizeof free_text);
        snprintf(value, sizeof value, "%s free", free_text);
        part_value(ui, describe(v), detail, value);
        uint32_t permille = usage_permille(f->total_bytes, f->free_bytes);
        snprintf(line, sizeof line, "%s used of %s", used_text, size_text);
        kui_column(ui, .key = kui_key("usage"), .width = KUI_GROW, .gap = 4,
                   .pad = { .left = 14, .right = 14, .bottom = 12 }) {
            /* Nearly full turns the bar amber at 90 %, red at 97 %. */
            kui_progress(ui, .name = line, .value = (int32_t)permille, .min = 0, .max = 1000,
                         .warn_at = 900, .danger_at = 970, .width = KUI_GROW);
            kui_text(ui, line, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
    }
    part_close(ui);
}

static void view(kui_ui *ui)
{
    view_keep(ui);

    part_heading(ui, "Volumes");
    if (!scanned) {
        /* The first scan: a spinner until every folder has answered. */
        part_card_open(ui, "scanning");
        kui_row(ui, .key = kui_key("busy"), .width = KUI_GROW, .gap = 10,
                .align_y = KUI_CENTER, .pad = { .left = 14, .right = 14, .top = 14,
                                                .bottom = 14 }) {
            kui_spinner(ui, .name = "Looking at the volumes");
            kui_text(ui, "Looking at the volumes...", .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
        part_close(ui);
    }
    for (int i = 0; i < volume_count; i++)
        view_volume(ui, &volumes[i]);
    if (scanned && volume_count == 0) {
        part_card_open(ui, "none");
        part_value(ui, "No volumes could be read", NULL, NULL);
        part_close(ui);
    }
    part_note(ui, "What is in memory (a \"ramfs\" volume, such as /tmp) is gone when Kovalen "
                  "shuts down; a FAT32 disk keeps its files, and Windows and Linux can read "
                  "it too. In the Terminal: 'df' lists the volumes, 'sudo fsck' checks a "
                  "disk.");

    /* What a paste or drop does with a name that is taken. */
    part_heading(ui, "Copying and moving");
    part_card_open(ui, "copying");
    struct system_prefs p;
    app_system_prefs(&p);
    static const char *const clashes[] = { "Ask me", "Rename" };
    part_choices(ui, "When a name is taken",
                 p.name_clash == SYSTEM_CLASH_RENAME
                     ? "The copy is named \"name (2)\", \"name (3)\" ... at once"
                     : "Those files wait in Transfers: Replace, Keep both or Skip, each",
                 ID_NAME_CLASH, clashes, 2, p.name_clash, true);
    part_line(ui);
    part_switch(ui, "Verify copies",
                "Read each copy back and compare it with the original (slower; moves "
                "are always verified)", ID_VERIFY_COPIES, p.verify_copies, true);
    part_line(ui);
    part_switch(ui, "Notify me when all transfers are done",
                "A notification once the last copy, move or delete has ended, saying how "
                "they ended (Do Not Disturb keeps it in the bell's list)",
                ID_NOTIFY_DONE, p.notify_done, true);
    part_close(ui);

    /* The disks themselves: the Disks app. */
    part_heading(ui, "Disks");
    part_card_open(ui, "disks");
    part_action(ui, "Open Disks", "Partitions, formatting, checking: the disks themselves",
                "Open Disks", ID_DISKS, 0, PART_NORMAL, !wm_standalone());
    part_close(ui);
}

static void update(int id, int value, const struct kui_msg *m)
{
    /* A switch's state comes in m->value: `value` is the CHOICE byte of
     * its message (page_msg), always 0 for a switch's PM(id). Reading
     * `value` here wrote "off" at every click, so the switches never
     * moved (K1042). A self-test may call with m NULL and the state in
     * `value` (as the Clipboard page allows). */
    bool on = m != NULL ? m->value != 0 : value != 0;
    if (id == ID_NAME_CLASH && value >= SYSTEM_CLASH_ASK && value <= SYSTEM_CLASH_RENAME) {
        struct system_prefs p;
        app_system_prefs(&p);
        if (p.name_clash != value) {
            p.name_clash = (uint8_t)value;
            app_save_system(&p);
        }
        return;
    }
    if (id == ID_VERIFY_COPIES) {
        struct system_prefs p;
        app_system_prefs(&p);
        if (p.verify_copies != on) {
            p.verify_copies = on;
            app_save_system(&p);
        }
        return;
    }
    if (id == ID_NOTIFY_DONE) {
        struct system_prefs p;
        app_system_prefs(&p);
        if (p.notify_done != on) {
            p.notify_done = on;
            app_save_system(&p);
        }
        return;
    }
    if (id == ID_DISKS && app_launch("/bin/disks"))
        app_toast(false, "Disks is starting in a window of its own.");
    /* By its full path (K539 final review): a bare name would fall back
     * to an installed app called "keepfiles". */
    if (id == ID_KEEP && app_launch("/bin/keepfiles"))
        app_toast(false, "Keep your files: a window of its own is opening.");
    if (id == ID_KEEP_ASK_AGAIN) {
        int err = disk_keep_choose(DISK_KEEP_ASK_AGAIN);
        if (err < 0)
            app_toast(true, "Can't note that on the stick: %s.", error_name(err));
        else
            app_toast(false, "Root's next login offers it again.");
        keep_look();
    }
}

const struct page page_storage = {
    .name = "Storage",
    .key = "storage",
    .keywords = "Keep files on this stick|Persistence=Keep files on this stick|"
                "Encrypted homes=Keep files on this stick|Keep files=Keep files on this stick|"
                "Volumes|Free space=Volumes|FAT32=Volumes|df=Volumes|"
                "Memory disk=Volumes|tmp=Volumes|Open Disks|Partitions=Open Disks|"
                "Format=Open Disks|Disks=Open Disks|When a name is taken|"
                "Name clash=When a name is taken|Replace=When a name is taken|"
                "Keep both=When a name is taken|Copying and moving=When a name is taken|"
                "Verify copies|Checksums=Verify copies|"
                "Notify me when all transfers are done|"
                "Transfers done=Notify me when all transfers are done",
    .icon = ICON_STORAGE,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .work = work,
};
