/*
 * app_icons.c - the apps' icons in three sizes (48, 32, 16 points), from
 * /res/NAME.bmp or an installed app's own picture (app_catalog.h). Moved
 * here from the desktop so Settings > Sound shows the flyout's very
 * pictures (K681).
 */
#include "app_catalog.h"
#include "kovalen.h"
#include "gfx/image.h"

/*
 * Shrink src into dst (any sizes, dst smaller) by averaging: each new
 * pixel is the mean of a 4x4 grid of samples over the source pixels it
 * covers. Plain bilinear scaling only looks at 4 source pixels, so
 * shrinking 48 -> 16 would skip most of them and look ragged. Pixels are
 * premultiplied, so averaging them directly is correct, transparency
 * included.
 */
static void shrink(struct gfx_surface *dst, const struct gfx_surface *src)
{
    for (int32_t y = 0; y < dst->height; y++) {
        for (int32_t x = 0; x < dst->width; x++) {
            uint32_t sum[4] = { 0, 0, 0, 0 };
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    int32_t px = (int32_t)(((int64_t)x * 4 + sx) * src->width / (dst->width * 4));
                    int32_t py = (int32_t)(((int64_t)y * 4 + sy) * src->height / (dst->height * 4));
                    uint32_t p = src->pixels[py * src->stride + px];
                    for (int c = 0; c < 4; c++)
                        sum[c] += (p >> (c * 8)) & 0xFF;
                }
            }
            uint32_t out = 0;
            for (int c = 0; c < 4; c++)
                out |= ((sum[c] + 8) / 16) << (c * 8);
            dst->pixels[y * dst->stride + x] = out;
        }
    }
}

static bool valid_icon_name(const char *name)
{
    size_t n = 0;
    for (; name[n] != '\0'; n++) {
        char c = name[n];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return n > 0 && n < 32;
}

/* The biggest icon file read, and the biggest picture decoded: an icon
 * is shown at 48 points at most, and an installed app's picture comes from
 * whoever made the package (K670 review: nothing bigger is even decoded). */
#define ICON_FILE_MAX (1024u * 1024)
#define ICON_SIDE_MAX 256

/* Load /res/NAME.bmp (or an installed app's picture, "@NAME") into the
 * three sizes. */
static bool load_icon(const struct app_catalog *c, struct app_icon *icon, const char *name)
{
    char path[FILE_PATH_MAX];
    if (name[0] == '@') {
        const struct app_catalog_app *a = app_catalog_find(c, name + 1);
        if (a == NULL || a->icon_path[0] == '\0')
            return false;
        snprintf(path, sizeof path, "%s", a->icon_path);
    } else {
        snprintf(path, sizeof path, "/res/%s.bmp", name);
    }
    uint8_t *data;
    size_t size;
    if (gfx_file_read_all(path, ICON_FILE_MAX, &data, &size) < 0)
        return false;
    struct gfx_decode_options options = { .max_side = ICON_SIDE_MAX,
                                          .max_pixels = ICON_SIDE_MAX * ICON_SIDE_MAX,
                                          .strict = true };
    struct gfx_surface image;
    int decoded = gfx_image_decode(data, size, &options, &image, NULL);
    memory_unmap(data);
    if (decoded < 0)
        return false;
    bool ok = image.width >= 16 && image.height >= 16 && image.width <= ICON_SIDE_MAX &&
              image.height <= ICON_SIDE_MAX &&
              gfx_surface_alloc(&icon->large, 48, 48) == 0 &&
              gfx_surface_alloc(&icon->medium, 32, 32) == 0 &&
              gfx_surface_alloc(&icon->small, 16, 16) == 0;
    if (ok) {
        if (image.width == 48 && image.height == 48)
            gfx_blit(&icon->large, 0, 0, &image, gfx_surface_rect(&image));
        else
            gfx_blit_scaled(&icon->large, gfx_surface_rect(&icon->large), &image,
                            gfx_surface_rect(&image), GFX_SCALE_SMOOTH);
        shrink(&icon->medium, &icon->large);
        shrink(&icon->small, &icon->large);
        strlcpy(icon->name, name, sizeof icon->name);
    } else {
        gfx_surface_free(&icon->large);
        gfx_surface_free(&icon->medium);
        gfx_surface_free(&icon->small);
    }
    gfx_image_free(&image);
    return ok;
}

/* If even the generic icon is missing, a plain grey square stands in. */
static const struct app_icon *fallback_icon(void)
{
    static struct app_icon plain;
    static uint32_t large[48 * 48], medium[32 * 32], small[16 * 16];
    if (plain.large.pixels == NULL) {
        gfx_surface_init(&plain.large, large, 48, 48, 48);
        gfx_surface_init(&plain.medium, medium, 32, 32, 32);
        gfx_surface_init(&plain.small, small, 16, 16, 16);
        gfx_fill_round_rect(&plain.large, gfx_rect_make(6, 6, 36, 36), 5, gfx_rgb(120, 130, 150));
        gfx_fill_round_rect(&plain.medium, gfx_rect_make(4, 4, 24, 24), 4, gfx_rgb(120, 130, 150));
        gfx_fill_round_rect(&plain.small, gfx_rect_make(2, 2, 12, 12), 2, gfx_rgb(120, 130, 150));
    }
    return &plain;
}

/* Which install an icon is of: an installed app's generation ("@NAME"),
 * "" for /res's pictures and for an app that is gone. */
static const char *generation_of(const struct app_catalog *c, const char *name)
{
    if (name[0] != '@')
        return "";
    const struct app_catalog_app *a = app_catalog_find(c, name + 1);
    return a != NULL ? a->gen : "";
}

/*
 * THE CACHE (audit 14 M4; 32 fixed slots before, never evicted, a slot
 * per missing name and per reinstall). One entry per icon NAME - the
 * package's identity for an installed app ("@NAME") - each malloc'd on
 * its own and never freed, so the pointer app_icon_get gives stays good
 * for the program's life (windows, the tray and drags keep it). What an
 * entry shows follows the install: a reinstalled app's new picture is
 * loaded INTO its entry (the old pictures freed), so a window that kept
 * the pointer shows the new picture and nothing leaks.
 *
 * At most APP_ICONS_LOADED_MAX entries hold pictures of their own (each
 * about 14 KiB): loading one more frees the least recently asked-for
 * one's pictures, and that entry shows the generic picture until it is
 * asked for again (then it is loaded again). The generic "app" entry is
 * never evicted (the others point at its pictures). The victim was not
 * asked for in the last APP_ICONS_LOADED_MAX calls, so a caller holding
 * a picture (a gfx_surface) only within a frame never sees it freed.
 *
 * A name with no picture (no such file, a broken one, an app that is
 * gone) takes no entry: a small ring remembers the last MISSING_MAX such
 * names, so the file isn't tried again every frame, and the generic
 * entry is returned.
 */
struct icon_entry {
    struct app_icon icon;               /* first: what callers get         */
    uint32_t        hash;               /* of the name, a quick compare    */
    bool            own;                /* holds pictures of its own       */
    bool            failed;             /* this install's picture failed   */
    uint64_t        used;               /* the last call that asked for it */
};

#define MISSING_MAX 64

static struct icon_entry **entries;
static int entry_count, entry_capacity, loaded_count;
static uint64_t clock_now;
static struct {
    char name[WM_ICON_MAX];
    char gen[24];
} missing[MISSING_MAX];
static int missing_next;

static uint32_t name_hash(const char *name)
{
    uint32_t h = 2166136261u;
    for (; *name != '\0'; name++)
        h = (h ^ (uint8_t)*name) * 16777619u;
    return h;
}

static struct icon_entry *find_entry(const char *name, uint32_t hash)
{
    for (int i = 0; i < entry_count; i++)
        if (entries[i]->hash == hash && strcmp(entries[i]->icon.name, name) == 0)
            return entries[i];
    return NULL;
}

static bool is_missing(const char *name, const char *gen)
{
    for (int i = 0; i < MISSING_MAX; i++)
        if (missing[i].name[0] != '\0' && strcmp(missing[i].name, name) == 0 &&
            strcmp(missing[i].gen, gen) == 0)
            return true;
    return false;
}

static void remember_missing(const char *name, const char *gen)
{
    strlcpy(missing[missing_next].name, name, sizeof missing[missing_next].name);
    strlcpy(missing[missing_next].gen, gen, sizeof missing[missing_next].gen);
    missing_next = (missing_next + 1) % MISSING_MAX;
}

/* Show the generic pictures (shared, never freed by this entry). */
static void show_generic(struct icon_entry *e, const struct app_icon *generic)
{
    if (e->own) {
        gfx_surface_free(&e->icon.large);
        gfx_surface_free(&e->icon.medium);
        gfx_surface_free(&e->icon.small);
        e->own = false;
        loaded_count--;
    }
    e->icon.large = generic->large;
    e->icon.medium = generic->medium;
    e->icon.small = generic->small;
}

/* Make room for one more entry with pictures: free the least recently
 * used one's (never the generic entry's). */
static void evict_one(const struct app_icon *generic)
{
    struct icon_entry *victim = NULL;
    for (int i = 0; i < entry_count; i++) {
        struct icon_entry *e = entries[i];
        if (e->own && &e->icon != generic && (victim == NULL || e->used < victim->used))
            victim = e;
    }
    if (victim != NULL)
        show_generic(victim, generic);
}

/* Load the picture of `name` (install `gen`) into a fresh icon; false if
 * there is none. */
static bool load_fresh(const struct app_catalog *c, const char *name, const char *gen,
                       const struct app_icon *generic, struct app_icon *out)
{
    memset(out, 0, sizeof *out);
    if (loaded_count >= APP_ICONS_LOADED_MAX && generic != NULL)
        evict_one(generic);
    if (!load_icon(c, out, name))
        return false;
    strlcpy(out->gen, gen, sizeof out->gen);
    return true;
}

static const struct app_icon *generic_icon(const struct app_catalog *c);

static const struct app_icon *get(const struct app_catalog *c, const char *name, bool generic_itself)
{
    const char *gen = generation_of(c, name);
    uint32_t hash = name_hash(name);
    struct icon_entry *e = find_entry(name, hash);
    if (e != NULL) {
        e->used = ++clock_now;
        bool current = strcmp(e->icon.gen, gen) == 0;
        if (current && (e->own || e->failed))
            return &e->icon;
        /* A new install, or pictures evicted: load again, into the entry. */
        const struct app_icon *generic = generic_itself ? fallback_icon() : generic_icon(c);
        struct app_icon fresh;
        if (load_fresh(c, name, gen, generic_itself ? NULL : generic, &fresh)) {
            show_generic(e, generic);   /* frees the old pictures, if any  */
            e->icon.large = fresh.large;
            e->icon.medium = fresh.medium;
            e->icon.small = fresh.small;
            e->own = true;
            e->failed = false;
            loaded_count++;
        } else {
            show_generic(e, generic);
            e->failed = true;
        }
        strlcpy(e->icon.gen, gen, sizeof e->icon.gen);
        return &e->icon;
    }
    if (!generic_itself && is_missing(name, gen))
        return generic_icon(c);
    const struct app_icon *generic = generic_itself ? NULL : generic_icon(c);
    struct app_icon fresh;
    bool loaded = load_fresh(c, name, gen, generic, &fresh);
    if (!loaded && !generic_itself) {
        remember_missing(name, gen);
        return generic;
    }
    /* A new entry (the generic one gets one even without its file, so
     * the pointer is the same every time). */
    if (entry_count == entry_capacity) {
        int capacity = entry_capacity == 0 ? 64 : entry_capacity * 2;
        struct icon_entry **grown = realloc(entries, (size_t)capacity * sizeof *grown);
        if (grown == NULL)
            goto no_memory;
        entries = grown;
        entry_capacity = capacity;
    }
    e = malloc(sizeof *e);
    if (e == NULL)
        goto no_memory;
    memset(e, 0, sizeof *e);
    e->hash = hash;
    e->used = ++clock_now;
    strlcpy(e->icon.name, name, sizeof e->icon.name);
    strlcpy(e->icon.gen, gen, sizeof e->icon.gen);
    if (loaded) {
        e->icon.large = fresh.large;
        e->icon.medium = fresh.medium;
        e->icon.small = fresh.small;
        e->own = true;
        loaded_count++;
    } else {
        show_generic(e, fallback_icon());
        e->failed = true;
    }
    entries[entry_count++] = e;
    return &e->icon;

no_memory:
    if (loaded) {
        gfx_surface_free(&fresh.large);
        gfx_surface_free(&fresh.medium);
        gfx_surface_free(&fresh.small);
    }
    return generic_itself ? fallback_icon() : generic;
}

/* The generic program icon ("app"): never evicted. */
static const struct app_icon *generic_icon(const struct app_catalog *c)
{
    return get(c, "app", true);
}

const struct app_icon *app_icon_get(const struct app_catalog *c, const char *name)
{
    if (name == NULL || (!valid_icon_name(name) && !(name[0] == '@' && valid_icon_name(name + 1))))
        name = "app";
    return get(c, name, strcmp(name, "app") == 0);
}

void app_icon_stats_test(int *entry_total, int *loaded)
{
    *entry_total = entry_count;
    *loaded = loaded_count;
}

/* For the tests: is the icon `name` of the install `gen` loaded? */
bool app_icon_cached_test(const char *name, const char *gen)
{
    struct icon_entry *e = find_entry(name, name_hash(name));
    return e != NULL && e->own && strcmp(e->icon.gen, gen) == 0;
}
