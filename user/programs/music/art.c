/*
 * art.c - what Music draws itself, as kui custom painters: the icons, the
 * covers (or a name's initials), the playing mark, the visualiser and the
 * buttons of the now-playing bar.
 *
 * Everything else in the window is kui's own elements in the decided look
 * (docs/DEFAULT_LOOK.md); these are the pictures no element is, drawn in
 * the theme's colours and at the window's scale, so the light theme and
 * 150% work as the controls around them do.
 *
 * The icons are shapes made of convex polygons and circles, rendered once
 * per size with 4x4 supersampling into coverage masks and kept: drawing
 * one is then a single gfx_fill_mask. Covers are read from the song's file
 * once, shrunk to COVER_SIZE and kept in a small cache (COVER_SLOTS), at
 * most COVER_LOADS_PER_VIEW new ones per frame so a page of new covers
 * never holds the window (or the sound, which is fed on this thread) for
 * long; main.c comes back for the rest a moment later.
 *
 * Painters run after the view, when kui paints; what they show is copied
 * into their slot during the view (struct art_ref), so the state may
 * change in between without a painter seeing half of it.
 */
#include "music.h"

#define PX(n)   kui_scaled((n), scale)
#define INK(t)  kui_theme_color(theme, KUI_C_##t)
#define FONT(t) kui_theme_font(theme, KUI_F_##t, scale)

/* ------------------------------------------------------------- icons -- */

#define ICON_MAX   160              /* pixels: a 40-point icon at 400%       */
#define POLY_MAX   8
#define ICON_SIZES 3                /* sizes kept per icon                   */

struct poly {
    int   count;
    float x[POLY_MAX], y[POLY_MAX];     /* in the unit square, clockwise */
};

/* Shapes, as unions of convex polygons (and circles, for the round ones). */
struct shape {
    int         polys;
    struct poly p[4];
    int         circles;
    float       cx[3], cy[3], r[3];     /* a negative radius cuts a hole */
};

static const struct shape shapes[ICON_COUNT] = {
    [ICON_PLAY]  = { 1, { { 3, { 0.28f, 0.84f, 0.28f }, { 0.14f, 0.5f, 0.86f } } }, 0, {0}, {0}, {0} },
    [ICON_PAUSE] = { 2, { { 4, { 0.24f, 0.42f, 0.42f, 0.24f }, { 0.16f, 0.16f, 0.84f, 0.84f } },
                          { 4, { 0.58f, 0.76f, 0.76f, 0.58f }, { 0.16f, 0.16f, 0.84f, 0.84f } } },
                     0, {0}, {0}, {0} },
    [ICON_NEXT]  = { 2, { { 3, { 0.18f, 0.66f, 0.18f }, { 0.2f, 0.5f, 0.8f } },
                          { 4, { 0.68f, 0.8f, 0.8f, 0.68f }, { 0.2f, 0.2f, 0.8f, 0.8f } } },
                     0, {0}, {0}, {0} },
    [ICON_PREV]  = { 2, { { 3, { 0.82f, 0.82f, 0.34f }, { 0.2f, 0.8f, 0.5f } },
                          { 4, { 0.2f, 0.32f, 0.32f, 0.2f }, { 0.2f, 0.2f, 0.8f, 0.8f } } },
                     0, {0}, {0}, {0} },
    [ICON_SPEAKER] = { 2, { { 4, { 0.1f, 0.3f, 0.3f, 0.1f }, { 0.36f, 0.36f, 0.64f, 0.64f } },
                            { 4, { 0.3f, 0.56f, 0.56f, 0.3f }, { 0.36f, 0.12f, 0.88f, 0.64f } } },
                       0, {0}, {0}, {0} },
    [ICON_NOTE]  = { 2, { { 4, { 0.56f, 0.66f, 0.66f, 0.56f }, { 0.12f, 0.12f, 0.74f, 0.74f } },
                          { 4, { 0.66f, 0.88f, 0.88f, 0.66f }, { 0.12f, 0.24f, 0.38f, 0.26f } } },
                     1, { 0.46f }, { 0.74f }, { 0.2f } },
    [ICON_FOLDER] = { 2, { { 4, { 0.08f, 0.42f, 0.5f, 0.08f }, { 0.2f, 0.2f, 0.3f, 0.3f } },
                           { 4, { 0.08f, 0.92f, 0.92f, 0.08f }, { 0.3f, 0.3f, 0.82f, 0.82f } } },
                      0, {0}, {0}, {0} },
    [ICON_PERSON] = { 1, { { 4, { 0.18f, 0.82f, 0.82f, 0.18f }, { 0.66f, 0.66f, 0.9f, 0.9f } } },
                      2, { 0.5f, 0.5f }, { 0.32f, 0.72f }, { 0.2f, 0.3f } },
    [ICON_DISC]   = { 0, { { 0, {0}, {0} } }, 2, { 0.5f, 0.5f }, { 0.5f, 0.5f }, { 0.42f, -0.1f } },
    [ICON_LIST]   = { 3, { { 4, { 0.12f, 0.88f, 0.88f, 0.12f }, { 0.2f, 0.2f, 0.3f, 0.3f } },
                           { 4, { 0.12f, 0.88f, 0.88f, 0.12f }, { 0.45f, 0.45f, 0.55f, 0.55f } },
                           { 4, { 0.12f, 0.66f, 0.66f, 0.12f }, { 0.7f, 0.7f, 0.8f, 0.8f } } },
                      0, {0}, {0}, {0} },
    /* three lines and a note: a list of songs */
    [ICON_PLAYLIST] = { 4, { { 4, { 0.1f, 0.62f, 0.62f, 0.1f }, { 0.18f, 0.18f, 0.28f, 0.28f } },
                             { 4, { 0.1f, 0.62f, 0.62f, 0.1f }, { 0.4f, 0.4f, 0.5f, 0.5f } },
                             { 4, { 0.1f, 0.42f, 0.42f, 0.1f }, { 0.62f, 0.62f, 0.72f, 0.72f } },
                             { 4, { 0.78f, 0.88f, 0.88f, 0.78f }, { 0.22f, 0.22f, 0.8f, 0.8f } } },
                        1, { 0.71f }, { 0.8f }, { 0.15f } },
};

struct icon_mask {
    int32_t  size;                  /* 0: free                               */
    uint8_t *mask;                  /* size x size coverage                  */
};
static struct icon_mask icon_cache[ICON_COUNT][ICON_SIZES];
static uint8_t icon_next[ICON_COUNT];   /* the slot to reuse next */

static bool in_poly(const struct poly *p, float x, float y)
{
    for (int i = 0; i < p->count; i++) {
        int j = (i + 1) % p->count;
        float cross = (p->x[j] - p->x[i]) * (y - p->y[i]) - (p->y[j] - p->y[i]) * (x - p->x[i]);
        if (cross < 0)
            return false;
    }
    return true;
}

static bool in_shape(const struct shape *sh, float x, float y)
{
    for (int c = 0; c < sh->circles; c++) {
        float dx = x - sh->cx[c], dy = y - sh->cy[c];
        float r = sh->r[c] < 0 ? -sh->r[c] : sh->r[c];
        if (sh->r[c] < 0 && dx * dx + dy * dy <= r * r)
            return false;           /* a hole */
    }
    for (int i = 0; i < sh->polys; i++)
        if (in_poly(&sh->p[i], x, y))
            return true;
    for (int c = 0; c < sh->circles; c++) {
        float dx = x - sh->cx[c], dy = y - sh->cy[c];
        if (sh->r[c] > 0 && dx * dx + dy * dy <= sh->r[c] * sh->r[c])
            return true;
    }
    return false;
}

/* The icon's coverage at `size` pixels, made on first use; NULL without
 * memory (the icon is then left out, nothing else). */
static const uint8_t *icon_mask(enum icon which, int32_t size)
{
    if (which >= ICON_COUNT || size <= 0 || size > ICON_MAX)
        return NULL;
    for (int k = 0; k < ICON_SIZES; k++)
        if (icon_cache[which][k].size == size)
            return icon_cache[which][k].mask;
    struct icon_mask *m = &icon_cache[which][icon_next[which]];
    icon_next[which] = (uint8_t)((icon_next[which] + 1) % ICON_SIZES);
    uint8_t *mask = realloc(m->mask, (size_t)size * (size_t)size);
    if (mask == NULL)
        return NULL;
    m->mask = mask;
    m->size = size;
    const struct shape *sh = &shapes[which];
    for (int32_t py = 0; py < size; py++)
        for (int32_t px = 0; px < size; px++) {
            int hits = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++)
                    hits += in_shape(sh, (px + (sx + 0.5f) / 4) / size,
                                     (py + (sy + 0.5f) / 4) / size);
            mask[py * size + px] = (uint8_t)(hits * 255 / 16);
        }
    return mask;
}

void icon_draw(struct gfx_surface *s, enum icon which, int32_t x, int32_t y, int32_t size,
               uint32_t color)
{
    const uint8_t *mask = icon_mask(which, size);
    if (mask != NULL)
        gfx_fill_mask(s, x, y, mask, size, size, size, color);
}

/* The icon as a picture of its own: white, its coverage as the alpha. kui
 * draws it as a shape in an element's colour (a nav item, a button). */
int icon_surface(enum icon which, int32_t size, struct gfx_surface *out)
{
    const uint8_t *mask = icon_mask(which, size);
    if (mask == NULL)
        return -ENOMEM;
    if (out->pixels != NULL && (out->width != size || out->height != size))
        gfx_surface_free(out);
    if (out->pixels == NULL && gfx_surface_alloc(out, size, size) < 0)
        return -ENOMEM;
    for (int32_t y = 0; y < size; y++)
        for (int32_t x = 0; x < size; x++)
            out->pixels[y * out->stride + x] = (uint32_t)mask[y * size + x] << 24 | 0xFFFFFFu;
    return 0;
}

/* Pictures for kui's image elements, one per use, made at the window's
 * scale and kept until it changes. */
enum picture { PIC_NAV, PIC_FOLDER = PIC_NAV + VIEW_COUNT, PIC_PLAY_ALL, PIC_SHUFFLE_ALL,
               PIC_BIG_NOTE, PIC_COUNT };
static struct gfx_surface pictures[PIC_COUNT];
static int32_t picture_px[PIC_COUNT];
static uint64_t pictures_made;          /* changes when any is made again */

static uint32_t window_scale(void)
{
    uint32_t scale = app.kui != NULL ? kui_scale(kui_app_ui(app.kui)) : 100;
    return scale != 0 ? scale : 100;
}

/* The shuffle arrows as a picture (white on clear, as icon_surface). */
static int shuffle_surface(int32_t size, struct gfx_surface *out, uint32_t scale)
{
    if (out->pixels != NULL && (out->width != size || out->height != size))
        gfx_surface_free(out);
    if (out->pixels == NULL && gfx_surface_alloc(out, size, size) < 0)
        return -ENOMEM;
    /* drawn white on black, then the brightness becomes the coverage */
    gfx_clear(out, gfx_rgb(0, 0, 0));
    draw_shuffle(out, gfx_rect_make(0, 0, size, size), gfx_rgb(0xFF, 0xFF, 0xFF), scale);
    for (int32_t y = 0; y < size; y++)
        for (int32_t x = 0; x < size; x++) {
            uint32_t *p = &out->pixels[y * out->stride + x];
            *p = (*p & 0xFFu) << 24 | 0xFFFFFFu;
        }
    return 0;
}

static const struct gfx_surface *picture(enum picture which, enum icon icon, int32_t points)
{
    uint32_t scale = window_scale();
    int32_t px = kui_scaled(points, scale);
    if (px < 1)
        px = 1;
    if (px > ICON_MAX)
        px = ICON_MAX;
    struct gfx_surface *s = &pictures[which];
    if (picture_px[which] != px || s->pixels == NULL) {
        int err = which == PIC_SHUFFLE_ALL ? shuffle_surface(px, s, scale)
                                           : icon_surface(icon, px, s);
        if (err < 0) {
            picture_px[which] = 0;
            return NULL;            /* without memory: the label alone */
        }
        picture_px[which] = px;
        pictures_made++;
    }
    return s;
}

const struct gfx_surface *nav_icon(enum view v)
{
    static const enum icon icons[VIEW_COUNT] = { ICON_NOTE, ICON_DISC, ICON_PERSON, ICON_FOLDER,
                                                 ICON_LIST, ICON_PLAYLIST };
    if ((unsigned)v >= VIEW_COUNT)
        return NULL;
    return picture((enum picture)(PIC_NAV + v), icons[v], 18);
}

const struct gfx_surface *folder_icon(void)
{
    return picture(PIC_FOLDER, ICON_FOLDER, 14);
}

const struct gfx_surface *button_icon(bool shuffle)
{
    return shuffle ? picture(PIC_SHUFFLE_ALL, ICON_PLAY, 24) : picture(PIC_PLAY_ALL, ICON_PLAY, 16);
}

const struct gfx_surface *big_note_icon(void)
{
    return picture(PIC_BIG_NOTE, ICON_NOTE, 56);
}

uint64_t icons_version(void)
{
    return pictures_made;
}

void icons_free(void)
{
    for (int i = 0; i < PIC_COUNT; i++) {
        if (pictures[i].pixels != NULL)
            gfx_surface_free(&pictures[i]);
        pictures[i] = (struct gfx_surface){ 0 };
        picture_px[i] = 0;
    }
    for (int i = 0; i < ICON_COUNT; i++)
        for (int k = 0; k < ICON_SIZES; k++) {
            free(icon_cache[i][k].mask);
            icon_cache[i][k] = (struct icon_mask){ 0 };
        }
}

void draw_shuffle(struct gfx_surface *s, struct gfx_rect r, uint32_t color, uint32_t scale)
{
    float w = (float)PX(2) < 1.0f ? 1.0f : (float)PX(2);
    float x0 = r.x + r.w * 0.22f, x1 = r.x + r.w * 0.72f;
    float y0 = r.y + r.h * 0.32f, y1 = r.y + r.h * 0.68f;
    gfx_draw_line_smooth(s, x0, y0, x1, y1, w, color);
    gfx_draw_line_smooth(s, x0, y1, x1, y0, w, color);
    /* Arrow heads at the right ends. */
    float a = r.w * 0.11f;
    gfx_draw_line_smooth(s, x1, y0, x1 - a, y0 - a * 0.2f, w, color);
    gfx_draw_line_smooth(s, x1, y0, x1 - a * 0.4f, y0 + a * 0.9f, w, color);
    gfx_draw_line_smooth(s, x1, y1, x1 - a, y1 + a * 0.2f, w, color);
    gfx_draw_line_smooth(s, x1, y1, x1 - a * 0.4f, y1 - a * 0.9f, w, color);
}

/* The loop with a gap in its top edge (painted in `ground`) and an arrow
 * head; with `one`, a small accent badge with a 1. */
static void draw_repeat(struct gfx_surface *s, struct gfx_rect r, uint32_t color, uint32_t ground,
                        bool one, const struct kui_theme *theme, uint32_t scale)
{
    float w = (float)PX(2) < 1.0f ? 1.0f : (float)PX(2);
    struct gfx_rect loop = gfx_rect_make(r.x + r.w / 4, r.y + r.h * 3 / 10, r.w / 2, r.h * 2 / 5);
    gfx_draw_round_rect(s, loop, PX(5), PX(2) > 0 ? PX(2) : 1, color);
    float ax = loop.x + loop.w * 0.62f, ay = loop.y + 1.0f;
    gfx_fill_rect(s, gfx_rect_make((int32_t)ax - PX(2), loop.y - PX(1), PX(5), PX(4)), ground);
    gfx_draw_line_smooth(s, ax + PX(2), ay, ax - PX(2), ay - PX(4), w, color);
    gfx_draw_line_smooth(s, ax + PX(2), ay, ax - PX(2), ay + PX(4), w, color);
    if (one) {
        gfx_fill_circle(s, loop.x + loop.w + PX(2), loop.y + loop.h + PX(1), PX(13) / 2.0f,
                        INK(ACCENT));
        gfx_draw_text_in(s, FONT(CAPTION),
                         gfx_rect_make(loop.x + loop.w - PX(5), loop.y + loop.h - PX(6), PX(14),
                                       PX(14)),
                         "1", GFX_ALIGN_CENTER, INK(ON_ACCENT));
    }
}

static void draw_waves(struct gfx_surface *s, struct gfx_rect r, uint32_t color, bool muted,
                       uint32_t volume, uint32_t scale)
{
    float w = (float)PX(2) < 1.0f ? 1.0f : (float)PX(2);
    float cx = r.x + r.w * 0.62f, cy = r.y + r.h * 0.5f;
    if (muted) {
        float d = r.w * 0.12f, x = cx + r.w * 0.14f;
        gfx_draw_line_smooth(s, x - d, cy - d, x + d, cy + d, w, color);
        gfx_draw_line_smooth(s, x - d, cy + d, x + d, cy - d, w, color);
        return;
    }
    int waves = volume == 0 ? 0 : volume < 40 ? 1 : 2;
    for (int i = 0; i < waves; i++) {
        float rad = r.w * (0.14f + 0.13f * i);
        /* An arc as three short lines. */
        float px = cx + rad * 0.5f, py = cy - rad * 0.866f;
        static const float c[4] = { 0.5f, 0.92f, 0.92f, 0.5f };
        static const float sn[4] = { -0.866f, -0.38f, 0.38f, 0.866f };
        for (int k = 1; k < 4; k++) {
            float qx = cx + rad * c[k], qy = cy + rad * sn[k];
            gfx_draw_line_smooth(s, px, py, qx, qy, w * 0.9f, color);
            px = qx;
            py = qy;
        }
    }
}

/* ------------------------------------------------------------- covers -- */

void covers_free(void)
{
    for (int i = 0; i < COVER_SLOTS; i++) {
        if (app.covers[i].image.pixels != NULL)
            gfx_surface_free(&app.covers[i].image);
        memset(&app.covers[i], 0, sizeof app.covers[i]);
    }
}

/* Read and shrink a song's cover; false if it isn't a picture we can show.
 * The offset and size come from the tags (hostile): bounded here, and the
 * picture decoder checks the rest. */
static bool load_cover(const struct song *song, struct gfx_surface *out)
{
    if (song->cover_size < 64 || song->cover_size > COVER_FILE_MAX ||
        song->cover_offset > song->file_size ||
        song->cover_size > song->file_size - song->cover_offset)
        return false;
    uint8_t *data = malloc(song->cover_size);
    if (data == NULL)
        return false;
    struct mreader r;
    bool ok = mr_open_file(&r, song->path) == 0;
    if (ok) {
        ok = mr_seek(&r, song->cover_offset) &&
             mr_read(&r, data, song->cover_size) == song->cover_size;
        mr_close(&r);
    }
    /* Any format the gfx library reads. A big JPEG is decoded at 1/2, 1/4
     * or 1/8 size while that still leaves the square at least COVER_SIZE:
     * far quicker, and the result is shrunk to COVER_SIZE anyway. */
    struct gfx_image_info info;
    struct gfx_surface full = { 0 };
    if (ok)
        ok = gfx_image_info(data, song->cover_size, &info) == 0 &&
             (info.format == GFX_FORMAT_JPEG ||     /* decoded smaller: see below */
              (info.width <= 4096 && info.height <= 4096));
    if (ok) {
        struct gfx_decode_options options = { 0 };
        int32_t side = info.width < info.height ? info.width : info.height;
        while (options.scale_shift < 3 && (side >> (options.scale_shift + 1)) >= COVER_SIZE)
            options.scale_shift++;
        ok = gfx_image_decode(data, song->cover_size, &options, &full, NULL) == 0 &&
             full.width > 0 && full.height > 0;
    }
    free(data);
    if (ok)
        ok = gfx_surface_alloc(out, COVER_SIZE, COVER_SIZE) == 0;
    if (ok) {
        /* The middle square of it, smoothly scaled. */
        int32_t side = full.width < full.height ? full.width : full.height;
        struct gfx_rect src = gfx_rect_make((full.width - side) / 2, (full.height - side) / 2,
                                            side, side);
        gfx_clear(out, gfx_rgb(0, 0, 0));
        gfx_blit_scaled(out, gfx_rect_make(0, 0, COVER_SIZE, COVER_SIZE), &full, src,
                        GFX_SCALE_SMOOTH);
    }
    if (full.pixels != NULL)
        gfx_image_free(&full);
    return ok;
}

/* A song's cover, if it has one we can show. Called by the view: a slot
 * shown in this frame (used == app.view_stamp) is never reused for
 * another in the same frame, so every painter's pointer stays good until
 * it has painted. */
/* A song's cover if it is loaded already (the media island's picture,
 * commands.c update_media): never loads, never takes a slot - the
 * now-playing bar's view loads it. */
const struct gfx_surface *cover_loaded(const struct song *s)
{
    if (s == NULL || s->cover_size == 0)
        return NULL;
    for (int i = 0; i < COVER_SLOTS; i++) {
        const struct cover_slot *c = &app.covers[i];
        if (c->song_id == s->id)
            return c->failed || c->image.pixels == NULL ? NULL : &c->image;
    }
    return NULL;
}

const struct gfx_surface *cover_for(const struct song *s)
{
    if (s == NULL || s->cover_size == 0)
        return NULL;
    struct cover_slot *oldest = NULL;
    for (int i = 0; i < COVER_SLOTS; i++) {
        struct cover_slot *c = &app.covers[i];
        if (c->song_id == s->id) {
            c->used = app.view_stamp;
            return c->failed ? NULL : &c->image;
        }
        if (c->used != app.view_stamp && (oldest == NULL || c->used < oldest->used))
            oldest = c;
    }
    if (oldest == NULL)
        return NULL;                /* every slot is on screen: initials */
    /* Not loaded: a few per frame, so a page of new covers can't hold the
     * window; main.c comes back for the rest (covers_pending). */
    if (app.cover_loads >= COVER_LOADS_PER_VIEW) {
        app.covers_pending = true;
        return NULL;
    }
    app.cover_loads++;
    if (oldest->image.pixels != NULL)
        gfx_surface_free(&oldest->image);
    memset(oldest, 0, sizeof *oldest);
    oldest->song_id = s->id;
    oldest->used = app.view_stamp;
    oldest->failed = !load_cover(s, &oldest->image);
    return oldest->failed ? NULL : &oldest->image;
}

static uint32_t name_color(const char *name)
{
    static const uint32_t colors[8] = {
        0x3A6EA5, 0x8E5A9B, 0x4E8F6A, 0xB0663C, 0x5C6BC0, 0xA2475E, 0x3E8E9A, 0x7A7A3A,
    };
    uint32_t h = 2166136261u;
    for (const char *p = name ? name : ""; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    uint32_t c = colors[h % 8];
    return gfx_rgb(c >> 16, (c >> 8) & 0xFF, c & 0xFF);
}

/* The cover, or the name's initials on its colour (a note when there are
 * no letters). The initials stay white: they sit on a strong colour. */
static void cover_or_initials(struct gfx_surface *s, struct gfx_rect r,
                              const struct gfx_surface *cover, const char *name, int32_t radius,
                              const struct kui_theme *theme, uint32_t scale)
{
    if (cover != NULL) {
        gfx_blit_scaled(s, r, cover, gfx_rect_make(0, 0, cover->width, cover->height),
                        GFX_SCALE_SMOOTH);
        return;
    }
    uint32_t c = name_color(name);
    gfx_fill_round_rect(s, r, radius, c);
    gfx_fill_gradient(s, gfx_rect_make(r.x, r.y + r.h / 2, r.w, r.h / 2),
                      gfx_rgba(0, 0, 0, 0), gfx_rgba(0, 0, 0, 0x30), GFX_VERTICAL);
    char initials[8];
    tags_initials(name && name[0] ? name : "?", initials);
    if (initials[0] == '\0') {
        int32_t size = r.w / 2 > PX(40) ? PX(40) : r.w / 2;
        icon_draw(s, ICON_NOTE, r.x + (r.w - size) / 2, r.y + (r.h - size) / 2, size,
                  gfx_rgba(0xFF, 0xFF, 0xFF, 0xD0));
        return;
    }
    const struct gfx_font *f = r.w >= PX(100) ? FONT(TITLE) : r.w >= PX(48) ? FONT(SUBTITLE)
                             : FONT(STRONG);
    gfx_draw_text_in(s, f, r, initials, GFX_ALIGN_CENTER, gfx_rgba(0xFF, 0xFF, 0xFF, 0xE8));
}

/* -------------------------------------------------------- the painters -- */

static uint64_t hash_text(uint64_t h, const char *t)
{
    for (const char *p = t ? t : ""; *p != '\0'; p++)
        h = (h ^ (uint8_t)*p) * 0x100000001B3ull;
    return (h ^ 0xFF) * 0x100000001B3ull;
}

static uint64_t hash_int(uint64_t h, uint64_t v)
{
    return (h ^ v) * 0x100000001B3ull;
}

/* A tile's picture (album cover or initials, artist circle, folder). */
static void paint_art(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale)
{
    const struct art_ref *a = user;
    struct gfx_rect sq = r.w < r.h ? gfx_rect_make(r.x, r.y, r.w, r.w)
                                   : gfx_rect_make(r.x + (r.w - r.h) / 2, r.y, r.h, r.h);
    switch (a->kind) {
    case ART_ARTIST: {
        gfx_fill_circle(s, sq.x + sq.w / 2.0f, sq.y + sq.h / 2.0f, sq.w / 2.0f - PX(4),
                        name_color(a->name));
        char initials[8];
        tags_initials(a->name[0] ? a->name : "?", initials);
        gfx_draw_text_in(s, FONT(TITLE), sq, initials, GFX_ALIGN_CENTER,
                         gfx_rgba(0xFF, 0xFF, 0xFF, 0xE8));
        break;
    }
    case ART_FOLDER: {
        gfx_fill_round_rect(s, sq, PX(8), INK(HOVER));
        int32_t size = PX(40);
        icon_draw(s, ICON_FOLDER, sq.x + (sq.w - size) / 2, sq.y + (sq.h - size) / 2, size,
                  gfx_rgb(0xE8, 0xB8, 0x4A));
        break;
    }
    default:
        cover_or_initials(s, sq, a->cover, a->name, PX(a->radius), theme, scale);
        break;
    }
}

void art_painter(struct kui_painter *p, struct art_ref *ref)
{
    uint64_t h = hash_text(0xCBF29CE484222325ull, ref->name);
    h = hash_int(h, ref->kind);
    h = hash_int(h, (uint64_t)(uintptr_t)ref->cover);
    h = hash_int(h, ref->cover != NULL ? ref->cover_id : 0);
    *p = (struct kui_painter){ .paint = paint_art, .user = ref, .version = h };
}

/* The bar's left: the cover (64 points), the title and who and from what. */
static void paint_now(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    const struct art_ref *a = user;
    int32_t side = PX(64);
    struct gfx_rect cover = gfx_rect_make(r.x, r.y + (r.h - side) / 2, side, side);
    if (a->song_id != 0 && (state & (KUI_ST_HOT | KUI_ST_FOCUSED)))
        gfx_fill_round_rect(s, r, PX(8), INK(HOVER));
    int32_t tx = cover.x + side + PX(14), tw = r.x + r.w - tx;
    if (a->song_id != 0) {
        cover_or_initials(s, cover, a->cover, a->name, PX(6), theme, scale);
        if (tw > 0) {
            gfx_draw_text_in(s, FONT(STRONG), gfx_rect_make(tx, cover.y + PX(8), tw, PX(22)),
                             a->text, GFX_ALIGN_LEFT, INK(TEXT));
            gfx_draw_text_in(s, FONT(CAPTION), gfx_rect_make(tx, cover.y + PX(32), tw, PX(20)),
                             a->sub, GFX_ALIGN_LEFT, INK(TEXT_3));
        }
    } else {
        gfx_fill_round_rect(s, cover, PX(6), INK(HOVER));
        icon_draw(s, ICON_NOTE, cover.x + PX(16), cover.y + PX(16), PX(32), INK(TEXT_3));
        if (tw > 0)
            gfx_draw_text_in(s, FONT(BODY), gfx_rect_make(tx, cover.y + PX(8), tw, PX(22)),
                             a->text, GFX_ALIGN_LEFT, INK(TEXT_2));
    }
}

void now_painter(struct kui_painter *p, struct art_ref *ref)
{
    uint64_t h = hash_text(0xCBF29CE484222325ull, ref->name);
    h = hash_text(h, ref->text);
    h = hash_text(h, ref->sub);
    h = hash_int(h, ref->song_id);
    h = hash_int(h, (uint64_t)(uintptr_t)ref->cover);
    h = hash_int(h, ref->cover != NULL ? ref->cover_id : 0);
    *p = (struct kui_painter){ .paint_state = paint_now, .user = ref, .version = h };
}

/* "This one is playing": three little bars, moving with the music. */
static void paint_mark(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    const struct mark_ref *m = user;
    uint32_t color = m->color;
    if (color == 0)
        color = INK(ACCENT_HOVER);
    int32_t base = r.y + (r.h + PX(14)) / 2;
    for (int i = 0; i < 3; i++) {
        int h = PX(m->height[i]);
        gfx_fill_rect(s, gfx_rect_make(r.x + PX(2) + i * PX(5), base - h, PX(3), h), color);
    }
    (void)theme;
}

void mark_painter(struct kui_painter *p, struct mark_ref *m, bool playing, uint32_t color)
{
    static const uint8_t still[3] = { 8, 13, 6 };
    for (int i = 0; i < 3; i++)
        m->height[i] = playing ? (uint8_t)(4 + app.vis_level[(i * 5 + 2) % VIS_BARS] * 10 / 255)
                               : still[i];
    m->color = color;
    uint64_t h = hash_int(0xCBF29CE484222325ull, color);
    for (int i = 0; i < 3; i++)
        h = hash_int(h, m->height[i]);
    *p = (struct kui_painter){ .paint = paint_mark, .user = m, .version = h };
}

/* --------------------------------------------------- the bar's buttons -- */

/* The hover and press pills of the bar's round-cornered buttons. */
static void pill(struct gfx_surface *s, struct gfx_rect r, uint32_t state,
                 const struct kui_theme *theme, uint32_t scale)
{
    if (state & KUI_ST_DISABLED)
        return;
    if (state & KUI_ST_PRESSED)
        gfx_fill_round_rect(s, r, PX(8), INK(PRESSED));
    else if (state & (KUI_ST_HOT | KUI_ST_FOCUSED))
        gfx_fill_round_rect(s, r, PX(8), INK(HOVER));
}

/* The button's square: the element is laid out at exactly its size, but
 * a painter never trusts that. */
static struct gfx_rect square(struct gfx_rect r)
{
    int32_t side = r.w < r.h ? r.w : r.h;
    return gfx_rect_make(r.x + (r.w - side) / 2, r.y + (r.h - side) / 2, side, side);
}

static void paint_shuffle(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    struct gfx_rect q = square(r);
    pill(s, q, state, theme, scale);
    uint32_t c = app.queue.shuffle ? INK(ACCENT_HOVER) : INK(TEXT_2);
    draw_shuffle(s, gfx_rect_inset(q, PX(4)), c, scale);     /* 4 larger, as before kui */
    if (app.queue.shuffle)
        gfx_fill_circle(s, q.x + q.w / 2.0f, q.y + q.h - PX(3), PX(2), c);
}

static void paint_transport(enum icon which, struct gfx_surface *s, struct gfx_rect r,
                            const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    struct gfx_rect q = square(r);
    pill(s, q, state, theme, scale);
    int32_t size = PX(18);
    icon_draw(s, which, q.x + (q.w - size) / 2, q.y + (q.h - size) / 2, size,
              state & KUI_ST_DISABLED ? INK(DISABLED) : INK(TEXT));
}

static void paint_prev(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    paint_transport(ICON_PREV, s, r, theme, scale, state);
}

static void paint_next(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    paint_transport(ICON_NEXT, s, r, theme, scale, state);
}

/* Play/pause: a light disc with a dark sign, as before (the one button
 * that stands out in the bar). The focus shows as an accent ring. */
static void paint_play(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    struct gfx_rect q = square(r);
    float cx = q.x + q.w / 2.0f, cy = q.y + q.h / 2.0f, rad = q.w / 2.0f;
    if (state & KUI_ST_FOCUSED)
        gfx_fill_circle(s, cx, cy, rad, INK(ACCENT));
    uint32_t face = state & KUI_ST_PRESSED ? gfx_rgb(0xD0, 0xD0, 0xD0)
                  : state & KUI_ST_HOT ? gfx_rgb(0xFF, 0xFF, 0xFF) : gfx_rgb(0xEE, 0xEE, 0xEE);
    gfx_fill_circle(s, cx, cy, state & KUI_ST_FOCUSED ? rad - PX(2) : rad, face);
    bool playing = app.player.state == PLAYER_PLAYING;
    int32_t size = PX(18);
    icon_draw(s, playing ? ICON_PAUSE : ICON_PLAY,
              q.x + (q.w - size) / 2 + (playing ? 0 : PX(1)), q.y + (q.h - size) / 2, size,
              gfx_rgb(0x18, 0x18, 0x18));
}

static void paint_repeat(void *user, struct gfx_surface *s, struct gfx_rect r,
                         const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    struct gfx_rect q = square(r);
    pill(s, q, state, theme, scale);
    /* the loop's gap is painted in what is under it: the bar, or a pill */
    uint32_t ground = INK(EDITOR);
    if (state & KUI_ST_PRESSED)
        ground = gfx_mix(ground, INK(PRESSED) | 0xFF000000u, INK(PRESSED) >> 24);
    else if (state & (KUI_ST_HOT | KUI_ST_FOCUSED))
        ground = gfx_mix(ground, INK(HOVER) | 0xFF000000u, INK(HOVER) >> 24);
    draw_repeat(s, gfx_rect_inset(q, PX(2)),                  /* 2 larger, as before */
                app.queue.repeat != REPEAT_OFF ? INK(ACCENT_HOVER) : INK(TEXT_2), ground,
                app.queue.repeat == REPEAT_ONE, theme, scale);
}

static void paint_mute(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    /* 32 points with a 24-point speaker, centred in what kui gave */
    struct gfx_rect q = square(r);
    int32_t side = PX(32) < q.w ? PX(32) : q.w;
    q = gfx_rect_make(q.x + (q.w - side) / 2, q.y + (q.h - side) / 2, side, side);
    pill(s, q, state, theme, scale);
    uint32_t c = state & KUI_ST_DISABLED ? INK(DISABLED) : INK(TEXT);
    /* (gfx_rect_inset grows a rectangle: the speaker is 3/4 of the button,
     * placed by hand as before kui) */
    struct gfx_rect in = gfx_rect_make(q.x + side / 8, q.y + side / 8, side - side / 4,
                                       side - side / 4);
    icon_draw(s, ICON_SPEAKER, in.x, in.y, in.w, c);
    draw_waves(s, in, c, app.muted || app.no_device, app.volume, scale);
}

/* The visualiser: VIS_BARS bars from the accent to a light blue; "off"
 * when turned off (a click turns it on again). */
static void paint_vis(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale, uint32_t state)
{
    (void)user;
    if (state & (KUI_ST_HOT | KUI_ST_FOCUSED))
        gfx_fill_round_rect(s, r, PX(6), INK(HOVER));
    if (!app.visualiser) {
        gfx_draw_text_in(s, FONT(CAPTION), r, "Visualiser off", GFX_ALIGN_CENTER, INK(TEXT_3));
        return;
    }
    int32_t bw = r.w / VIS_BARS;
    bool playing = app.player.state == PLAYER_PLAYING;
    for (int i = 0; i < VIS_BARS; i++) {
        int32_t h = playing ? PX(2) + (int32_t)app.vis_level[i] * (r.h - PX(6)) / 255 : PX(2);
        struct gfx_rect bar = gfx_rect_make(r.x + i * bw + 1, r.y + r.h - PX(3) - h,
                                            bw - 2 > 0 ? bw - 2 : 1, h);
        uint32_t c = gfx_mix(INK(ACCENT), gfx_rgb(0x8E, 0xC8, 0xFF),
                             (uint32_t)(i * 255 / VIS_BARS));
        gfx_fill_rect(s, bar, c);
    }
}

/* The sidebar's name: a note in an accent circle. */
static void paint_logo(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    int32_t d = PX(28);
    struct gfx_rect q = gfx_rect_make(r.x, r.y + (r.h - d) / 2, d, d);
    gfx_fill_circle(s, q.x + d / 2.0f, q.y + d / 2.0f, d / 2.0f, INK(ACCENT));
    int32_t size = PX(20);
    icon_draw(s, ICON_NOTE, q.x + (d - size) / 2, q.y + (d - size) / 2, size, INK(ON_ACCENT));
}

static const struct kui_painter shuffle_p = { .paint_state = paint_shuffle };
static const struct kui_painter prev_p = { .paint_state = paint_prev };
static const struct kui_painter play_p = { .paint_state = paint_play };
static const struct kui_painter next_p = { .paint_state = paint_next };
static const struct kui_painter repeat_p = { .paint_state = paint_repeat };
static const struct kui_painter mute_p = { .paint_state = paint_mute };
static const struct kui_painter vis_p = { .paint_state = paint_vis };
static const struct kui_painter logo_p = { .paint = paint_logo };

/* The painters that read `app` directly carry, in their version, what
 * they show from it: kui redraws them only when that changes. */
static struct kui_painter bar_painters[BAR_PAINTERS];

const struct kui_painter *bar_painter(enum bar_painter which)
{
    static const struct kui_painter *const base[BAR_PAINTERS] = {
        [BP_SHUFFLE] = &shuffle_p, [BP_PREV] = &prev_p, [BP_PLAY] = &play_p,
        [BP_NEXT] = &next_p, [BP_REPEAT] = &repeat_p, [BP_MUTE] = &mute_p,
        [BP_VIS] = &vis_p, [BP_LOGO] = &logo_p,
    };
    if ((unsigned)which >= BAR_PAINTERS)
        return &logo_p;
    struct kui_painter *p = &bar_painters[which];
    *p = *base[which];
    uint64_t h = 0xCBF29CE484222325ull;
    switch (which) {
    case BP_SHUFFLE: h = hash_int(h, app.queue.shuffle); break;
    case BP_PLAY:    h = hash_int(h, app.player.state == PLAYER_PLAYING); break;
    case BP_REPEAT:  h = hash_int(h, app.queue.repeat); break;
    case BP_MUTE:
        h = hash_int(hash_int(h, app.muted || app.no_device),
                     app.volume == 0 ? 0 : app.volume < 40 ? 1 : 2);
        break;
    case BP_VIS:
        h = hash_int(hash_int(h, app.visualiser), app.player.state == PLAYER_PLAYING);
        for (int i = 0; app.visualiser && app.player.state == PLAYER_PLAYING && i < VIS_BARS;
             i++)
            h = hash_int(h, app.vis_level[i]);
        break;
    default:
        break;
    }
    p->version = h;
    return p;
}

/* -------------------------------------------------------- visualiser -- */

/*
 * VIS_BARS bands from 50 Hz to 14 kHz (spaced evenly in pitch), each
 * measured with the Goertzel algorithm - one frequency of a Fourier
 * transform, in integers - over the last 512 samples heard. 20 bands x
 * 512 samples is about 10 000 multiplications, 25 times a second: nothing.
 * The coefficients assume 48 kHz, the engine's output rate.
 */
#define VIS_N 512
static int32_t vis_coef[VIS_BARS];          /* 2 cos(w), Q14 */
static bool vis_ready;

bool visualiser_update(void)
{
    if (!vis_ready) {
        double f = 50.0;
        for (int i = 0; i < VIS_BARS; i++) {
            /* 50 Hz * 280^(i / (VIS_BARS - 1)): 1.345 is 280^(1/19) */
            vis_coef[i] = (int32_t)(2.0 * music_cos(2.0 * 3.14159265358979 * f / 48000.0) *
                                    16384.0);
            f *= 1.345;
        }
        vis_ready = true;
    }
    static int16_t frames[VIS_N * 2];
    size_t n = player_peek_heard(&app.player, frames, VIS_N);
    bool changed = false;
    for (int b = 0; b < VIS_BARS; b++) {
        int64_t s1 = 0, s2 = 0;
        int64_t c = vis_coef[b];
        for (size_t i = 0; i < n; i++) {
            int64_t x = ((int32_t)frames[2 * i] + frames[2 * i + 1]) >> 1;
            int64_t s0 = x + ((c * s1) >> 14) - s2;
            s2 = s1;
            s1 = s0;
        }
        /* |X|^2 = s1^2 + s2^2 - c s1 s2, scaled down to stay in 64 bits. */
        int64_t a = s1 >> 8, d = s2 >> 8;
        int64_t power = a * a + d * d - ((c * a) >> 14) * d;
        if (power < 1)
            power = 1;
        /* Level: about 3 dB per bit of the power. */
        int bits = 63 - __builtin_clzll((uint64_t)power);
        int frac = bits >= 4 ? (int)((power >> (bits - 4)) & 15) : 0;
        int level = (bits * 16 + frac - 16 * 14) * 255 / (16 * 18);
        level += b * 3;                     /* music has less energy up high */
        if (level < 0)
            level = 0;
        if (level > 255)
            level = 255;
        int old = app.vis_level[b];
        int shown = level >= old ? level : (old - 22 > level ? old - 22 : level);
        if (shown != old) {
            app.vis_level[b] = (uint8_t)shown;
            changed = true;
        }
    }
    return changed;
}
