/*
 * scene.c - Files headless in a made-up home: its reference pictures
 * (user/include/golden.h; PLAN.md TK7). The self-test hashes them, so a
 * change to the look is seen and looked at (`files --selftest
 * --golden-out DIR` saves them).
 *
 * Nothing here asks the disk, the accounts or the desktop: alice's home
 * (/home/alice) with a dozen entries, two drives besides the system's,
 * a starred folder, fixed dates. The listing goes through the same code
 * a real folder does (main.c's install_listing: sorting, the selection,
 * the path bar; its context menu), only app.scene keeps it from watching
 * the folder or asking whether it is writable. The same state gives the
 * same picture on every run.
 *
 * The window is the real one: files_app_def's kui app, made headless
 * (kui_app_create), described by view.c from the state set here, and
 * painted by kui into the picture. The window's self-test drives the
 * same app (files_scene_open) by keys, clicks and agents' actions.
 */
#include "files.h"

#define GIB       (1024ull * 1024ull * 1024ull)
#define DAY       86400
#define BASE_TIME 1796379120        /* 2026-12-04 10:12 */

struct scene_entry {
    const char *name;
    enum item_kind kind;
    uint64_t size;
    int64_t age;                    /* seconds before BASE_TIME */
};

/* alice's home. ".Trash" is there too, as on a real disk: install_listing
 * leaves it out (it has its own place). */
static const struct scene_entry home[] = {
    { "Desktop", KIND_FOLDER, 0, 2 * DAY },
    { "Documents", KIND_FOLDER, 0, 3 * 3600 },
    { "Music", KIND_FOLDER, 0, 9 * DAY },
    { "Pictures", KIND_FOLDER, 0, 5 * DAY },
    { "Projects", KIND_FOLDER, 0, 1800 },
    { ".Trash", KIND_FOLDER, 0, 4 * DAY },
    { ".profile", KIND_TEXT, 220, 60 * DAY },
    { "notes.txt", KIND_TEXT, 12697, 0 },
    { "plan.md", KIND_TEXT, 4100, 7200 },
    { "photos-2026.zip", KIND_FILE, 48234112, 12 * DAY },
    { "song.flac", KIND_AUDIO, 31457280, 30 * DAY },
    { "sunset.bmp", KIND_IMAGE, 2359350, 6 * DAY },
    { "trip.mp4", KIND_VIDEO, 734003200, 20 * DAY },
};

static int scene_listing(struct listing *out, const char *path,
                         const struct scene_entry *entries, size_t count)
{
    memset(out, 0, sizeof *out);
    strlcpy(out->path, path, sizeof out->path);
    size_t names = 0;
    for (size_t i = 0; i < count; i++)
        names += strlen(entries[i].name) + 1;
    out->items = calloc(count > 0 ? count : 1, sizeof *out->items);
    out->names = malloc(names > 0 ? names : 1);
    if (out->items == NULL || out->names == NULL) {
        listing_free(out);
        return -ENOMEM;
    }
    out->capacity = count;
    out->names_capacity = names;
    for (size_t i = 0; i < count; i++) {
        struct item *it = &out->items[out->count++];
        size_t n = strlen(entries[i].name);
        it->name = (uint32_t)out->names_used;
        it->name_length = (uint16_t)n;
        memcpy(out->names + out->names_used, entries[i].name, n + 1);
        out->names_used += n + 1;
        it->kind = (uint8_t)entries[i].kind;
        it->size = entries[i].size;
        it->modified = BASE_TIME - entries[i].age;
        if (entries[i].kind == KIND_FOLDER) {
            out->folders++;
        } else {
            out->files++;
            out->bytes += entries[i].size;
        }
    }
    return 0;
}

static void scene_volume(const char *path, const char *name, enum volume_kind kind,
                         const char *type, const char *device, uint64_t total, uint64_t free,
                         bool read_only)
{
    struct volume *v = &app.volumes[app.volume_count++];
    memset(v, 0, sizeof *v);
    strlcpy(v->path, path, sizeof v->path);
    strlcpy(v->name, name, sizeof v->name);
    v->kind = kind;
    strlcpy(v->fs.type, type, sizeof v->fs.type);
    strlcpy(v->fs.device, device, sizeof v->fs.device);
    v->fs.total_bytes = total;
    v->fs.free_bytes = free;
    v->fs.block_size = 4096;
    v->fs.read_only = read_only;
}

static void scene_place(enum place_kind kind, const char *path, const char *label, int volume)
{
    struct place *p = &app.places[app.place_count++];
    memset(p, 0, sizeof *p);
    p->kind = (uint8_t)kind;
    p->volume = (int8_t)volume;
    strlcpy(p->path, path, sizeof p->path);
    strlcpy(p->label, label, sizeof p->label);
}

/* What load_places would find in alice's session. */
static void scene_home(void)
{
    files_scene_clear();
    memset(&app, 0, sizeof app);
    app.scene = app.headless = true;
    app.sort = SORT_NAME;
    app.focus = app.anchor = -1;
    app.volume = -1;
    strlcpy(app.home, "/home/alice", sizeof app.home);
    strlcpy(app.trash, "/home/alice/.Trash", sizeof app.trash);
    strlcpy(app.trash_files, "/home/alice/.Trash/files", sizeof app.trash_files);
    app.trash_full = true;

    scene_volume("/", "System (memory)", VOLUME_MEMORY, "ramfs", "", 2 * GIB, 1536ull << 20,
                 false);
    scene_volume("/disk", "Local disk", VOLUME_DISK, "fat32", "sata0p1", 64 * GIB, 41 * GIB,
                 false);
    scene_volume("/usb0", "KOVALEN (USB drive)", VOLUME_USB, "fat32", "usb0p1", 16 * GIB,
                 3 * GIB, false);
    scene_volume("/bin", "Programs", VOLUME_SYSTEM, "ramfs", "", 96ull << 20, 0, true);

    scene_place(PLACE_HOME, app.home, "Home", -1);
    scene_place(PLACE_DESKTOP, "/home/alice/Desktop", "Desktop", -1);
    scene_place(PLACE_RECENT, TAG_RECENT, "Recent", -1);
    scene_place(PLACE_STARRED, TAG_STARRED, "Starred", -1);
    scene_place(PLACE_TRASH, app.trash_files, "Trash", -1);
    scene_place(PLACE_BOOKMARK, "/home/alice/Projects", "Projects", -1);
    scene_place(PLACE_DRIVES, TAG_COMPUTER, "Drives", -1);
    for (int i = 0; i < app.volume_count; i++)
        if (app.volumes[i].kind != VOLUME_SYSTEM)
            scene_place(PLACE_DRIVE, app.volumes[i].path, app.volumes[i].name, i);
    files_scene_star("/home/alice/Projects");
    files_scene_star("/home/alice/notes.txt");
}

/* Select the entry called `name` (the view's index of it, -1). */
static long scene_select(const char *name)
{
    for (size_t i = 0; i < app.list.count; i++) {
        if (strcmp(item_name(&app.list, &app.list.items[i]), name) != 0)
            continue;
        set_selected((long)i, true);
        set_focus((long)i);
        app.anchor = (long)i;
        return (long)i;
    }
    return -1;
}

/* Timers and tasks, the messages they and the events sent, a frame. */
void files_scene_step(kui_app *a, uint64_t now_ms)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_tick(a, now_ms);
    kui_app_event(a, &none);
    kui_app_frame(a, SCENE_W, SCENE_H);
}

/* The app, headless, its first frame described. */
static int scene_start(kui_app **out)
{
    *out = NULL;
    struct kui_app_def def = files_app_def(SCENE_W, SCENE_H);
    int r = kui_app_create(&def, out);
    if (r < 0)
        return r;
    return 0;
}

/* alice's home (or the Computer page), installed in the app. */
static int scene_fill(bool computer)
{
    struct listing l;
    int err = computer ? scene_listing(&l, TAG_COMPUTER, NULL, 0)
                       : scene_listing(&l, app.home, home, sizeof home / sizeof home[0]);
    if (err < 0)
        return err;
    if (computer)
        l.virtual_view = true;
    files_scene_install(&l);
    listing_free(&l);                   /* (emptied: taken over) */
    app.volume = app.mode == MODE_FOLDER ? 0 : -1;  /* the home is on "/" (memory) */
    return 0;
}

void files_scene_close(kui_app *a)
{
    if (a != NULL)
        kui_app_destroy(a);             /* cancels and waits for the tasks */
    app.kapp = NULL;
    files_scene_clear();
    memset(&app, 0, sizeof app);
}

int files_scene_open(kui_app **out)
{
    scene_home();
    int r = scene_start(out);
    if (r == 0)
        r = scene_fill(false);
    if (r == 0)
        r = kui_app_frame(*out, SCENE_W, SCENE_H);
    if (r < 0) {
        files_scene_close(*out);
        *out = NULL;
    }
    return r;
}

int files_scene(int which, struct gfx_surface *out)
{
    memset(out, 0, sizeof *out);
    if (which == FILES_SCENE_PROPERTIES)
        return properties_scene(out);
    if (gfx_surface_alloc(out, SCENE_W, SCENE_H) < 0) {
        memset(out, 0, sizeof *out);
        return -ENOMEM;
    }
    scene_home();
    app.icons = which == FILES_SCENE_ICONS;
    kui_app *a = NULL;
    int err = scene_start(&a);
    if (err == 0)
        err = scene_fill(which == FILES_SCENE_COMPUTER);
    if (err < 0) {
        files_scene_close(a);
        gfx_surface_free(out);
        memset(out, 0, sizeof *out);
        return err;
    }
    switch (which) {
    case FILES_SCENE_LIST:
        scene_select("notes.txt");
        scene_select("plan.md");
        break;
    case FILES_SCENE_ICONS:
        scene_select("sunset.bmp");
        break;
    case FILES_SCENE_MENU:
        /* notes.txt's menu, opened where the pointer was on its row */
        scene_select("notes.txt");
        files_scene_menu(330, 300);
        break;
    case FILES_SCENE_COMPUTER:
        app.card_focus = 1;
        break;
    default:
        break;
    }
    kui_app_frame(a, SCENE_W, SCENE_H);
    files_scene_step(a, 1000);
    files_scene_step(a, 1000);          /* what a frame measured, laid out */
    kui_paint(kui_app_ui(a), out, true);
    files_scene_close(a);
    return 0;
}
