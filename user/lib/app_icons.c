/*
 * app_icons.c - the apps' icons in three sizes (48, 32, 16 points), from
 * /res/NAME.bmp or an installed app's own picture (app_catalog.h). Moved
 * here from the desktop so Settings > Sound shows the flyout's very
 * pictures (K681).
 */
#include "app_catalog.h"
#include "kovalen.h"
#include "gfx/image.h"

#define MAX_ICONS 32

static struct app_icon icons[MAX_ICONS];
static int icon_count;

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

const struct app_icon *app_icon_get(const struct app_catalog *c, const char *name)
{
    if (name == NULL || (!valid_icon_name(name) && !(name[0] == '@' && valid_icon_name(name + 1))))
        name = "app";
    /* Kept by name AND install: a reinstalled app's new picture is loaded
     * again (K670 review). The old one stays where it is - a window may
     * still hold it - but is never found again. */
    const char *gen = generation_of(c, name);
    for (int i = 0; i < icon_count; i++)
        if (strcmp(icons[i].name, name) == 0 && strcmp(icons[i].gen, gen) == 0)
            return &icons[i];
    if (icon_count < MAX_ICONS && load_icon(c, &icons[icon_count], name)) {
        strlcpy(icons[icon_count].gen, gen, sizeof icons[icon_count].gen);
        return &icons[icon_count++];
    }
    /* Missing or broken: use the generic one (and remember that, so we
     * don't try to load the file again and again). */
    const struct app_icon *generic = strcmp(name, "app") == 0 ? fallback_icon() : app_icon_get(c, "app");
    if (icon_count < MAX_ICONS) {
        icons[icon_count] = *generic;   /* shares the pictures: never freed */
        strlcpy(icons[icon_count].name, name, sizeof icons[icon_count].name);
        strlcpy(icons[icon_count].gen, gen, sizeof icons[icon_count].gen);
        return &icons[icon_count++];
    }
    return generic;
}

/* For the tests: is the icon `name` of the install `gen` loaded? */
bool app_icon_cached_test(const char *name, const char *gen)
{
    for (int i = 0; i < icon_count; i++)
        if (strcmp(icons[i].name, name) == 0 && strcmp(icons[i].gen, gen) == 0)
            return true;
    return false;
}
