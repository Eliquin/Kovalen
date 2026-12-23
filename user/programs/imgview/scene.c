/*
 * scene.c - Photos headless in a made-up Pictures folder: the state its
 * reference pictures are drawn from (user/include/golden.h; PLAN.md TK7)
 * and the window's self-test starts from.
 *
 * Nothing here reads the disk or starts a helper: kovi's Pictures folder
 * (/home/kovi/Pictures) with a dozen names, the shown photo and every
 * thumbnail painted on the spot by synth.c (the same seed, the same
 * pixels), put into the loader where a helper's results would go
 * (loader_scene_*), fixed camera data and dates. One thumbnail is a file
 * that can't be read, as a real folder has. The same state gives the
 * same picture on every run.
 */
#include "selftest.h"

#define SCENE_FOLDER   "/home/kovi/Pictures"
#define SCENE_PHOTO_W  1200
#define SCENE_PHOTO_H  800
#define SCENE_BASE     1796379120        /* 2026-12-04 10:12 */

static const char *const scene_names[] = {
    "Beach.jpg", "Canyon.jpg", "City at night.png", "Forest.jpg", "Harbour.jpg",
    "Lake.jpg", "Lighthouse.jpg", "Mountains.jpg", "Old town.jpg", "Sunset.jpg",
    "Waves.gif", "broken.png",
};
#define SCENE_COUNT ((int)(sizeof scene_names / sizeof scene_names[0]))

int photos_scene_count(void)
{
    return SCENE_COUNT;
}

/* A thumbnail of picture i: its synthetic photo shrunk to fit 160. */
static int scene_thumb(int i)
{
    struct gfx_surface big, small;
    int32_t w = 480, h = 320;
    if (gfx_surface_alloc(&big, w, h) < 0)
        return -ENOMEM;
    synth_photo(&big, 7000u + (uint32_t)i * 977u);
    int32_t tw = THUMB_SIZE, th = THUMB_SIZE * h / w;
    if (gfx_surface_alloc(&small, tw, th) < 0) {
        gfx_surface_free(&big);
        return -ENOMEM;
    }
    gfx_blit_scaled(&small, gfx_surface_rect(&small), &big, gfx_surface_rect(&big),
                    GFX_SCALE_SMOOTH);
    int r = loader_scene_thumb(i, &small, false);
    gfx_surface_free(&small);
    gfx_surface_free(&big);
    return r;
}

/*
 * Fill `f` with the scene's folder and the loader with its pictures:
 * picture `current` decoded (with camera data), every thumbnail made.
 * The loader must be in scene mode (loader_scene_begin); it is given the
 * folder here. 0, or -ENOMEM.
 */
int photos_scene_fill(struct folder *f, int current)
{
    folder_free(f);
    memset(f, 0, sizeof *f);
    strlcpy(f->path, SCENE_FOLDER, sizeof f->path);
    for (int i = 0; i < SCENE_COUNT; i++)
        if (folder_insert(f, scene_names[i]) < 0)
            return -ENOMEM;
    loader_set_folder(f);
    int broken = folder_find(f, "broken.png");
    for (int i = 0; i < SCENE_COUNT; i++) {
        int r = i == broken ? loader_scene_thumb(i, NULL, true) : scene_thumb(i);
        if (r < 0)
            return r;
    }
    if (current < 0 || current >= SCENE_COUNT)
        return 0;
    struct gfx_surface photo;
    if (gfx_surface_alloc(&photo, SCENE_PHOTO_W, SCENE_PHOTO_H) < 0)
        return -ENOMEM;
    synth_photo(&photo, 7000u + (uint32_t)current * 977u);
    struct gfx_image_info info;
    memset(&info, 0, sizeof info);
    info.format = GFX_FORMAT_JPEG;
    info.stored_width = SCENE_PHOTO_W;
    info.stored_height = SCENE_PHOTO_H;
    info.bit_depth = 8;
    info.channels = 3;
    info.orientation = 1;
    info.frame_count = 1;
    strlcpy(info.color, "RGB", sizeof info.color);
    struct gfx_exif exif;
    memset(&exif, 0, sizeof exif);
    exif.present = true;
    exif.orientation = 1;
    strlcpy(exif.make, "Kovalen", sizeof exif.make);
    strlcpy(exif.model, "Kovalen Camera K1", sizeof exif.model);
    strlcpy(exif.date_taken, "2026:08:14 18:42:07", sizeof exif.date_taken);
    exif.exposure_num = 1;
    exif.exposure_den = 250;
    exif.fnumber_num = 28;
    exif.fnumber_den = 10;
    exif.focal_num = 35;
    exif.focal_den = 1;
    exif.iso = 200;
    exif.flash = 0;
    exif.has_gps = true;
    exif.latitude_e7 = 446012340;
    exif.longitude_e7 = 262345670;
    int r = loader_scene_picture(current, &photo, &info, &exif, 2486311,
                                 SCENE_BASE - 86400 * 3);
    gfx_surface_free(&photo);
    return r;
}
