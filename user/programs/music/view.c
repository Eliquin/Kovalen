/*
 * view.c - what Music looks like, and what the pointer does to it.
 *
 *   +----------+--------------------------------------------+
 *   | Music    |  Songs                     [Play] [Shuffle] |
 *   | [search] |  #  Title        Artist    Album  Year Time |
 *   | Songs    |  1  ...                                     |
 *   | Albums   |                                             |
 *   | Artists  |  (or the tiles of albums, artists, folders) |
 *   | Folders  |                                             |
 *   | Queue    |                                             |
 *   | LIBRARY  |                                             |
 *   +----------+--------------------------------------------+
 *   | [cover] Title     (shuffle) |< (>) >| (repeat)   vis  vol |
 *   |         Artist    0:42 ======o--------- 3:07             |
 *   +-------------------------------------------------------+
 *
 * Only the visible rows and tiles are drawn, so a library of 20 000 songs
 * draws as fast as one of 20. The bar at the bottom changes while playing
 * (the time once a second, the visualiser 25 times a second): it is drawn
 * and presented on its own, never the whole window.
 *
 * The icons are shapes made of convex polygons, rendered once with 4x4
 * supersampling into coverage masks and kept: drawing one is then a
 * single gfx_fill_mask.
 */
#include "music.h"

static const char *const view_names[VIEW_COUNT] = { "Songs", "Albums", "Artists", "Folders",
                                                    "Queue" };
static const char *const column_names[COL_COUNT] = { "#", "Title", "Artist", "Album", "Year",
                                                     "Time", "Format" };

#define COLOR_MAIN      LOOK_WINDOW
#define COLOR_SIDE      LOOK_SIDEBAR
#define COLOR_BAR       gfx_rgb(0x20, 0x20, 0x20)

static struct gfx_rect empty_rect(void)
{
    return gfx_rect_make(0, 0, 0, 0);
}

static bool tiles_shown(void)
{
    return app.view >= VIEW_ALBUMS && app.view <= VIEW_FOLDERS && app.group_open < 0;
}

/* ------------------------------------------------------------- layout -- */

void layout_compute(const struct gfx_surface *s, struct layout *l)
{
    memset(l, 0, sizeof *l);
    int32_t w = s->width, h = s->height;
    int32_t top_h = h - BAR_H > 0 ? h - BAR_H : 0;
    l->all = gfx_rect_make(0, 0, w, h);
    l->side = gfx_rect_make(0, 0, SIDE_W, top_h);
    l->main = gfx_rect_make(SIDE_W, 0, w - SIDE_W > 0 ? w - SIDE_W : 0, top_h);
    l->bar = gfx_rect_make(0, top_h, w, h - top_h);

    /* The sidebar. */
    l->search = gfx_rect_make(12, 56, SIDE_W - 24, LOOK_FIELD_H);
    for (int i = 0; i < VIEW_COUNT; i++)
        l->nav[i] = gfx_rect_make(8, 100 + i * (NAV_ITEM_H + 2), SIDE_W - 16, NAV_ITEM_H);
    l->status = gfx_rect_make(12, top_h - 44, SIDE_W - 24, 36);
    l->folders_button = gfx_rect_make(12, top_h - 84, SIDE_W - 24, LOOK_BUTTON_H);

    /* The view's header. */
    struct gfx_rect m = l->main;
    l->header = gfx_rect_make(m.x + 24, 0, m.w - 48, HEADER_H);
    int32_t right = m.x + m.w - 24, by = 22;
    if (app.view == VIEW_QUEUE) {
        l->clear_queue = gfx_rect_make(right - 120, by, 120, 32);
    } else if (!tiles_shown()) {
        l->shuffle_all = gfx_rect_make(right - 112, by, 112, 32);
        l->play_all = gfx_rect_make(right - 112 - 10 - 96, by, 96, 32);
    }
    if (app.group_open >= 0)
        l->back = gfx_rect_make(m.x + 16, by, 32, 32);
    int32_t y = HEADER_H;
    if (app.message[0] != '\0') {
        l->message = gfx_rect_make(m.x + 16, y, m.w - 32, MESSAGE_H - 6);
        y += MESSAGE_H;
    }
    l->body = gfx_rect_make(m.x, y, m.w, m.y + m.h - y > 0 ? m.y + m.h - y : 0);
    l->scrollbar = gfx_rect_make(m.x + m.w - LOOK_SCROLLBAR_SIZE - MUSIC_SCROLLBAR_EDGE_GAP,
                                 y + (tiles_shown() ? 0 : TABLE_HEAD_H),
                                 LOOK_SCROLLBAR_SIZE, 0);
    if (tiles_shown()) {
        int32_t lw = m.w - 16 - LOOK_SCROLLBAR_SIZE - MUSIC_SCROLLBAR_EDGE_GAP -
                     MUSIC_SCROLLBAR_LIST_GAP;
        l->list = gfx_rect_make(m.x + 16, y, lw, l->body.h);
        l->tiles_per_row = (l->list.w + TILE_GAP) / (TILE_W + TILE_GAP);
        if (l->tiles_per_row < 1)
            l->tiles_per_row = 1;
    } else {
        int32_t lw = m.w - 12 - LOOK_SCROLLBAR_SIZE - MUSIC_SCROLLBAR_EDGE_GAP -
                     MUSIC_SCROLLBAR_LIST_GAP;
        l->table_head = gfx_rect_make(m.x + 12, y, lw, TABLE_HEAD_H);
        l->list = gfx_rect_make(m.x + 12, y + TABLE_HEAD_H, lw,
                                l->body.h - TABLE_HEAD_H > 0 ? l->body.h - TABLE_HEAD_H : 0);
        /* Columns: fixed ones first, the text ones share what is left;
         * narrow windows drop Format, then Year, then Album. */
        int32_t fixed[COL_COUNT] = { 44, 0, 0, 0, 56, 60, 76 };
        bool show[COL_COUNT] = { true, true, true, true, lw >= 600, true, lw >= 680 };
        show[COL_ALBUM] = lw >= 470;
        int32_t rest = lw;
        for (int c = 0; c < COL_COUNT; c++)
            if (show[c])
                rest -= fixed[c];
        if (rest < 120)
            rest = 120;
        int32_t share_total = 45 + 28 + (show[COL_ALBUM] ? 27 : 0);
        l->col_w[COL_NUMBER] = fixed[COL_NUMBER];
        l->col_w[COL_TITLE] = rest * 45 / share_total;
        l->col_w[COL_ARTIST] = rest * 28 / share_total;
        l->col_w[COL_ALBUM] = show[COL_ALBUM] ? rest - l->col_w[COL_TITLE] - l->col_w[COL_ARTIST]
                                              : 0;
        for (int c = COL_YEAR; c < COL_COUNT; c++)
            l->col_w[c] = show[c] ? fixed[c] : 0;
        int32_t x = l->list.x;
        for (int c = 0; c < COL_COUNT; c++) {
            l->col_x[c] = x;
            x += l->col_w[c];
        }
        l->col_x[COL_COUNT] = x;
    }
    l->scrollbar.h = l->list.h;

    /* The now-playing bar. */
    struct gfx_rect b = l->bar;
    int32_t cx = w / 2;
    l->cover = gfx_rect_make(16, b.y + 14, 64, 64);
    l->shuffle = gfx_rect_make(cx - 112, b.y + 12, 34, 34);
    l->prev = gfx_rect_make(cx - 66, b.y + 12, 34, 34);
    l->play = gfx_rect_make(cx - 20, b.y + 9, 40, 40);
    l->next = gfx_rect_make(cx + 32, b.y + 12, 34, 34);
    l->repeat = gfx_rect_make(cx + 78, b.y + 12, 34, 34);
    int32_t seek_w = w * 34 / 100;
    if (seek_w > 560)
        seek_w = 560;
    if (seek_w < 160)
        seek_w = 160;
    l->seek = gfx_rect_make(cx - seek_w / 2, b.y + 54, seek_w, 26);
    l->time_now = gfx_rect_make(l->seek.x - 58, l->seek.y, 50, l->seek.h);
    l->time_total = gfx_rect_make(l->seek.x + seek_w + 8, l->seek.y, 50, l->seek.h);
    int32_t left_end = (l->time_now.x < l->shuffle.x ? l->time_now.x : l->shuffle.x) - 16;
    int32_t text_x = l->cover.x + l->cover.w + 14;
    int32_t text_w = left_end - text_x;
    if (text_w < 0)
        text_w = 0;
    l->title = gfx_rect_make(text_x, b.y + 22, text_w, 22);
    l->artist = gfx_rect_make(text_x, b.y + 46, text_w, 20);
    l->volume = gfx_rect_make(w - 16 - 104, b.y + 32, 104, 28);
    l->mute = gfx_rect_make(l->volume.x - 40, b.y + 30, 32, 32);
    l->visualiser = gfx_rect_make(l->mute.x - 12 - 84, b.y + 24, 84, 44);
    int32_t used = (l->time_total.x + l->time_total.w > l->repeat.x + l->repeat.w
                    ? l->time_total.x + l->time_total.w : l->repeat.x + l->repeat.w) + 16;
    if (l->visualiser.x < used)
        l->visualiser = empty_rect();
    if (l->mute.x < used) {
        l->mute = empty_rect();
        l->volume = empty_rect();
    }
}

/* ------------------------------------------------------------- icons -- */

enum icon { ICON_PLAY, ICON_PAUSE, ICON_PREV, ICON_NEXT, ICON_SPEAKER, ICON_NOTE,
            ICON_FOLDER, ICON_PERSON, ICON_DISC, ICON_LIST, ICON_COUNT };

#define ICON_MAX   40
#define POLY_MAX   8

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
};

struct icon_mask {
    int32_t size;                   /* 0: not made yet                       */
    uint8_t mask[ICON_MAX * ICON_MAX];
};
static struct icon_mask icon_cache[ICON_COUNT][2];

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

static void draw_icon(struct gfx_surface *s, enum icon which, int32_t x, int32_t y, int32_t size,
                      uint32_t color)
{
    if (which >= ICON_COUNT || size <= 0 || size > ICON_MAX)
        return;
    struct icon_mask *m = &icon_cache[which][0];
    if (m->size != 0 && m->size != size)
        m = &icon_cache[which][1];
    if (m->size != size) {
        /* Render it: 16 samples a pixel. */
        const struct shape *sh = &shapes[which];
        for (int32_t py = 0; py < size; py++)
            for (int32_t px = 0; px < size; px++) {
                int hits = 0;
                for (int sy = 0; sy < 4; sy++)
                    for (int sx = 0; sx < 4; sx++)
                        hits += in_shape(sh, (px + (sx + 0.5f) / 4) / size,
                                         (py + (sy + 0.5f) / 4) / size);
                m->mask[py * size + px] = (uint8_t)(hits * 255 / 16);
            }
        m->size = size;
    }
    gfx_fill_mask(s, x, y, m->mask, size, size, size, color);
}

static void draw_shuffle(struct gfx_surface *s, struct gfx_rect r, uint32_t color)
{
    float x0 = r.x + r.w * 0.22f, x1 = r.x + r.w * 0.72f;
    float y0 = r.y + r.h * 0.32f, y1 = r.y + r.h * 0.68f;
    gfx_draw_line_smooth(s, x0, y0, x1, y1, 2.0f, color);
    gfx_draw_line_smooth(s, x0, y1, x1, y0, 2.0f, color);
    /* Arrow heads at the right ends. */
    float a = r.w * 0.11f;
    gfx_draw_line_smooth(s, x1, y0, x1 - a, y0 - a * 0.2f, 2.0f, color);
    gfx_draw_line_smooth(s, x1, y0, x1 - a * 0.4f, y0 + a * 0.9f, 2.0f, color);
    gfx_draw_line_smooth(s, x1, y1, x1 - a, y1 + a * 0.2f, 2.0f, color);
    gfx_draw_line_smooth(s, x1, y1, x1 - a * 0.4f, y1 - a * 0.9f, 2.0f, color);
}

static void draw_repeat(struct gfx_surface *s, struct gfx_rect r, uint32_t color, bool one)
{
    struct gfx_rect loop = gfx_rect_make(r.x + r.w / 4, r.y + r.h * 3 / 10, r.w / 2, r.h * 2 / 5);
    gfx_draw_round_rect(s, loop, 5, 2, color);
    /* A gap with an arrow head in the top edge. */
    float ax = loop.x + loop.w * 0.62f, ay = loop.y + 1.0f;
    gfx_fill_rect(s, gfx_rect_make((int32_t)ax - 2, loop.y - 1, 5, 4), COLOR_BAR);
    gfx_draw_line_smooth(s, ax + 2, ay, ax - 2, ay - 4, 2.0f, color);
    gfx_draw_line_smooth(s, ax + 2, ay, ax - 2, ay + 4, 2.0f, color);
    if (one) {
        gfx_fill_circle(s, loop.x + loop.w + 2.0f, loop.y + loop.h + 1.0f, 6.5f, LOOK_ACCENT);
        gfx_draw_text_in(s, look_font(LOOK_FONT_SMALL),
                         gfx_rect_make(loop.x + loop.w - 5, loop.y + loop.h - 6, 14, 14), "1",
                         GFX_ALIGN_CENTER, LOOK_TEXT);
    }
}

static void draw_waves(struct gfx_surface *s, struct gfx_rect r, uint32_t color, bool muted,
                       uint32_t volume)
{
    float cx = r.x + r.w * 0.62f, cy = r.y + r.h * 0.5f;
    if (muted) {
        float d = r.w * 0.12f, x = cx + r.w * 0.14f;
        gfx_draw_line_smooth(s, x - d, cy - d, x + d, cy + d, 2.0f, color);
        gfx_draw_line_smooth(s, x - d, cy + d, x + d, cy - d, 2.0f, color);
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
            gfx_draw_line_smooth(s, px, py, qx, qy, 1.8f, color);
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

/* Read and shrink a song's cover; false if it isn't a picture we can show. */
static bool load_cover(const struct song *song, struct gfx_surface *out)
{
    if (song->cover_size < 64 || song->cover_size > COVER_FILE_MAX)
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

const struct gfx_surface *cover_for(const struct song *s)
{
    if (s == NULL || s->cover_size == 0)
        return NULL;
    struct cover_slot *oldest = &app.covers[0];
    for (int i = 0; i < COVER_SLOTS; i++) {
        struct cover_slot *c = &app.covers[i];
        if (c->song_id == s->id) {
            c->used = ++app.cover_clock;
            return c->failed ? NULL : &c->image;
        }
        if (c->used < oldest->used)
            oldest = c;
    }
    /* Not loaded: a few per frame, so a page of new covers can't freeze
     * the window; the rest come on the next frames. */
    if (app.cover_loads >= 2) {
        app.covers_pending = true;
        app_invalidate(DIRTY_MAIN | DIRTY_BAR);
        return NULL;
    }
    app.cover_loads++;
    if (oldest->image.pixels != NULL)
        gfx_surface_free(&oldest->image);
    memset(oldest, 0, sizeof *oldest);
    oldest->song_id = s->id;
    oldest->used = ++app.cover_clock;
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

void draw_cover_or_initials(struct gfx_surface *s, struct gfx_rect r, const struct song *song,
                            const char *name, int32_t radius)
{
    const struct gfx_surface *cover = cover_for(song);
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
        int32_t size = r.w / 2 > ICON_MAX ? ICON_MAX : r.w / 2;
        draw_icon(s, ICON_NOTE, r.x + (r.w - size) / 2, r.y + (r.h - size) / 2, size,
                  gfx_rgba(0xFF, 0xFF, 0xFF, 0xD0));
        return;
    }
    const struct gfx_font *f = look_font(r.w >= 100 ? LOOK_FONT_TITLE
                                         : r.w >= 48 ? LOOK_FONT_MEDIUM : LOOK_FONT_BOLD);
    gfx_draw_text_in(s, f, r, initials, GFX_ALIGN_CENTER, gfx_rgba(0xFF, 0xFF, 0xFF, 0xE8));
}

/* ------------------------------------------------------------ scrolling -- */

static int64_t content_height(const struct layout *l)
{
    if (tiles_shown()) {
        int64_t rows = ((int64_t)app.tile_count + l->tiles_per_row - 1) / l->tiles_per_row;
        return rows * (TILE_H + TILE_GAP) + 8;
    }
    return (int64_t)app.row_count * ROW_H;
}

static void clamp_scroll(const struct layout *l)
{
    int64_t max = content_height(l) - l->list.h;
    if (max < 0)
        max = 0;
    if (app.scroll > max)
        app.scroll = max;
    if (app.scroll < 0)
        app.scroll = 0;
}

static bool current_layout(struct layout *l)
{
    struct gfx_surface *s = app.window ? wm_window_surface(app.window) : NULL;
    if (s == NULL)
        return false;
    layout_compute(s, l);
    return true;
}

void view_scroll_to_row(long row)
{
    struct layout l;
    if (row < 0 || !current_layout(&l))
        return;
    int64_t top, height;
    if (tiles_shown()) {
        top = (int64_t)(row / l.tiles_per_row) * (TILE_H + TILE_GAP);
        height = TILE_H + TILE_GAP;
    } else {
        top = (int64_t)row * ROW_H;
        height = ROW_H;
    }
    if (top < app.scroll)
        app.scroll = top;
    else if (top + height > app.scroll + l.list.h)
        app.scroll = top + height - l.list.h;
    clamp_scroll(&l);
    app_invalidate(DIRTY_MAIN);
}

long view_page_rows(void)
{
    struct layout l;
    if (!current_layout(&l))
        return 10;
    if (tiles_shown())
        return l.tiles_per_row * (l.list.h / (TILE_H + TILE_GAP) > 0
                                  ? l.list.h / (TILE_H + TILE_GAP) : 1);
    return l.list.h / ROW_H > 1 ? l.list.h / ROW_H - 1 : 1;
}

/* -------------------------------------------------------- the sidebar -- */

static void draw_nav_icon(struct gfx_surface *s, enum view v, int32_t x, int32_t y, uint32_t c)
{
    static const enum icon icons[VIEW_COUNT] = { ICON_NOTE, ICON_DISC, ICON_PERSON,
                                                 ICON_FOLDER, ICON_LIST };
    draw_icon(s, icons[v], x, y, 18, c);
}

static void draw_side(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->side, COLOR_SIDE);
    gfx_draw_vline(s, l->side.x + l->side.w - 1, 0, l->side.h, gfx_rgba(0, 0, 0, 0x60));
    /* The name, with a note in an accent circle. */
    gfx_fill_circle(s, 28.0f, 28.0f, 14.0f, LOOK_ACCENT);
    draw_icon(s, ICON_NOTE, 18, 18, 20, LOOK_TEXT);
    gfx_draw_text_in(s, look_font(LOOK_FONT_MEDIUM), gfx_rect_make(52, 10, 140, 36), "Music",
                     GFX_ALIGN_LEFT, LOOK_TEXT);

    look_field(s, l->search, app.search, app.search_length, app.search_length,
               app.search_length, "Search  (Ctrl+F)",
               (app.search_focused ? LOOK_FOCUS : 0) | (app.hot == HIT_SEARCH ? LOOK_HOT : 0));

    for (int i = 0; i < VIEW_COUNT; i++) {
        struct gfx_rect r = l->nav[i];
        unsigned flags = app.view == (enum view)i ? LOOK_ON
                       : app.hot == HIT_NAV && app.hot_index == i ? LOOK_HOT : 0;
        look_nav_item(s, r, flags);
        draw_nav_icon(s, (enum view)i, r.x + 12, r.y + (r.h - 18) / 2, LOOK_TEXT);
        gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), gfx_rect_make(r.x + 42, r.y, 110, r.h),
                         view_names[i], GFX_ALIGN_LEFT, LOOK_TEXT);
        char count[24] = "";
        if (i == VIEW_QUEUE && app.queue.count > 0)
            snprintf(count, sizeof count, "%zu", app.queue.count);
        if (count[0])
            gfx_draw_text_in(s, look_font(LOOK_FONT_SMALL),
                             gfx_rect_make(r.x + r.w - 60, r.y, 50, r.h), count,
                             GFX_ALIGN_RIGHT, flags & LOOK_ON ? LOOK_TEXT : LOOK_TEXT_3);
    }

    /* The library's folders. */
    int32_t y = l->nav[VIEW_COUNT - 1].y + NAV_ITEM_H + 18;
    gfx_draw_text(s, look_font(LOOK_FONT_SMALL), 16, y, "LIBRARY", LOOK_TEXT_3);
    y += 20;
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL);
    for (size_t i = 0; i < app.lib.folder_count && y + 18 < l->folders_button.y - 6; i++) {
        draw_icon(s, ICON_FOLDER, 16, y + 1, 14, LOOK_TEXT_3);
        gfx_draw_text_fit(s, small, 36, y, app.lib.folders[i], SIDE_W - 48, LOOK_TEXT_2);
        y += 20;
    }
    if (app.lib.folder_count == 0)
        gfx_draw_text(s, small, 16, y, "No folders yet", LOOK_TEXT_3);
    look_button(s, l->folders_button, "Library folders...", LOOK_BUTTON_NORMAL,
                app.hot == HIT_FOLDERS_BUTTON ? LOOK_HOT : 0);

    /* What the library is doing. */
    char line1[96], line2[96] = "";
    size_t songs = 0;
    uint64_t total_ms = 0;
    for (size_t i = 0; i < app.lib.count; i++)
        if (!app.lib.songs[i].transient) {
            songs++;
            total_ms += app.lib.songs[i].duration_ms;
        }
    if (app.lib.scanning) {
        snprintf(line1, sizeof line1, "Looking for music... %u found",
                 (unsigned)app.lib.scan_found);
        const char *now = strrchr(app.lib.scan_now, '/');
        strlcpy(line2, now && now[1] ? now + 1 : app.lib.scan_now, sizeof line2);
    } else {
        snprintf(line1, sizeof line1, "%zu song%s", songs, songs == 1 ? "" : "s");
        uint64_t minutes = total_ms / 60000;
        if (songs > 0 && minutes >= 120)
            snprintf(line2, sizeof line2, "%llu hours %llu min of music",
                     (unsigned long long)(minutes / 60), (unsigned long long)(minutes % 60));
        else if (songs > 0)
            snprintf(line2, sizeof line2, "%llu min of music", (unsigned long long)minutes);
    }
    gfx_draw_text_fit(s, small, l->status.x + 4, l->status.y, line1, l->status.w - 4,
                      app.lib.scanning ? LOOK_ACCENT_HOVER : LOOK_TEXT_3);
    gfx_draw_text_fit(s, small, l->status.x + 4, l->status.y + 16, line2, l->status.w - 4,
                      LOOK_TEXT_3);
}

/* --------------------------------------------------------- the header -- */

static void draw_header(struct gfx_surface *s, const struct layout *l)
{
    const char *title = view_names[app.view];
    char sub[160] = "";
    int32_t x = l->header.x;
    if (app.group_open >= 0 && (size_t)app.group_open < app.group_count) {
        const struct group *g = &app.groups[app.group_open];
        title = g->name[0] ? g->name : "Unknown";
        look_hover(s, l->back, LOOK_RADIUS, app.hot == HIT_BACK ? LOOK_HOT : 0);
        look_chevron(s, l->back.x + 16.0f, l->back.y + 16.0f, 2, LOOK_TEXT);
        x = l->back.x + l->back.w + 10;
        char length[24];
        format_duration(g->duration_ms, length, sizeof length);
        if (app.view == VIEW_ALBUMS && g->sub != NULL && g->sub[0])
            snprintf(sub, sizeof sub, "%s  \xC2\xB7  %u song%s, %s%s", g->sub, g->songs,
                     g->songs == 1 ? "" : "s", length, "");
        else if (app.view == VIEW_FOLDERS && g->sub != NULL)
            snprintf(sub, sizeof sub, "%s  \xC2\xB7  %u song%s, %s", g->sub, g->songs,
                     g->songs == 1 ? "" : "s", length);
        else
            snprintf(sub, sizeof sub, "%u song%s, %s", g->songs, g->songs == 1 ? "" : "s",
                     length);
        if (app.view == VIEW_ALBUMS && g->year > 0) {
            size_t n = strlen(sub);
            snprintf(sub + n, sizeof sub - n, "  \xC2\xB7  %u", g->year);
        }
    } else if (tiles_shown()) {
        snprintf(sub, sizeof sub, "%zu %s", app.tile_count,
                 app.view == VIEW_ALBUMS ? (app.tile_count == 1 ? "album" : "albums")
                 : app.view == VIEW_ARTISTS ? (app.tile_count == 1 ? "artist" : "artists")
                 : (app.tile_count == 1 ? "folder" : "folders"));
    } else {
        uint64_t ms = 0;
        for (size_t r = 0; r < app.row_count; r++) {
            const struct song *song = row_song((long)r);
            if (song)
                ms += song->duration_ms;
        }
        char length[24];
        format_duration((uint32_t)(ms > 0xFFFFFFFFu ? 0xFFFFFFFFu : ms), length, sizeof length);
        snprintf(sub, sizeof sub, "%zu song%s%s%s", app.row_count, app.row_count == 1 ? "" : "s",
                 app.row_count ? ", " : "", app.row_count ? length : "");
        if (app.view == VIEW_QUEUE && app.queue.shuffle)
            snprintf(sub + strlen(sub), sizeof sub - strlen(sub), "  \xC2\xB7  shuffled");
    }
    if (app.search_length > 0) {
        size_t n = strlen(sub);
        snprintf(sub + n, sizeof sub - n, "  \xC2\xB7  matching \xE2\x80\x9C%s\xE2\x80\x9D",
                 app.search);
    }
    int32_t right = l->play_all.w > 0 ? l->play_all.x - 12
                  : l->clear_queue.w > 0 ? l->clear_queue.x - 12 : l->header.x + l->header.w;
    gfx_draw_text_in(s, look_font(LOOK_FONT_TITLE), gfx_rect_make(x, 12, right - x, 30), title,
                     GFX_ALIGN_LEFT, LOOK_TEXT);
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), gfx_rect_make(x, 42, right - x, 20), sub,
                     GFX_ALIGN_LEFT, LOOK_TEXT_3);

    bool any = app.row_count > 0;
    if (l->play_all.w > 0) {
        unsigned f = (app.hot == HIT_PLAY_ALL ? LOOK_HOT : 0) | (any ? 0 : LOOK_OFF);
        uint32_t c = look_button(s, l->play_all, NULL, LOOK_BUTTON_PRIMARY, f);
        draw_icon(s, ICON_PLAY, l->play_all.x + 14, l->play_all.y + 8, 16, c);
        gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL),
                         gfx_rect_make(l->play_all.x + 36, l->play_all.y, 50, 32), "Play all",
                         GFX_ALIGN_LEFT, c);
        f = (app.hot == HIT_SHUFFLE_ALL ? LOOK_HOT : 0) | (any ? 0 : LOOK_OFF);
        c = look_button(s, l->shuffle_all, NULL, LOOK_BUTTON_NORMAL, f);
        draw_shuffle(s, gfx_rect_make(l->shuffle_all.x + 8, l->shuffle_all.y + 4, 24, 24), c);
        gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL),
                         gfx_rect_make(l->shuffle_all.x + 38, l->shuffle_all.y, 70, 32),
                         "Shuffle", GFX_ALIGN_LEFT, c);
    }
    if (l->clear_queue.w > 0)
        look_button(s, l->clear_queue, "Clear queue", LOOK_BUTTON_NORMAL,
                    (app.hot == HIT_CLEAR_QUEUE ? LOOK_HOT : 0) |
                    (app.queue.count ? 0 : LOOK_OFF));
}

static void draw_message(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->message;
    uint32_t fill = app.message_error ? gfx_rgba(0xE5, 0x4B, 0x4B, 0x30)
                                      : gfx_rgba(0x2D, 0x7D, 0xD2, 0x30);
    uint32_t edge = app.message_error ? gfx_rgba(0xE5, 0x4B, 0x4B, 0x80)
                                      : gfx_rgba(0x2D, 0x7D, 0xD2, 0x80);
    gfx_fill_round_rect(s, r, LOOK_CARD_RADIUS, fill);
    gfx_draw_round_rect(s, r, LOOK_CARD_RADIUS, 1, edge);
    look_badge(s, r.x + 8, r.y + (r.h - 18) / 2, 18,
               app.message_error ? LOOK_BADGE_WARNING : LOOK_BADGE_INFO);
    gfx_draw_text_in(s, look_font(LOOK_FONT_NORMAL), gfx_rect_make(r.x + 34, r.y, r.w - 42, r.h),
                     app.message, GFX_ALIGN_LEFT, LOOK_TEXT);
}

/* ------------------------------------------------------ the song table -- */

static bool row_is_current(long row, const struct song *s)
{
    if (s == NULL)
        return false;
    if (app.view == VIEW_QUEUE)
        return (long)app.rows[row] == app.queue.current;
    const struct song *c = current_song();
    return c != NULL && c->id == s->id;
}

static void draw_playing_mark(struct gfx_surface *s, int32_t x, int32_t y, uint32_t color)
{
    /* Three little bars: "this one is playing". */
    static const int heights[3] = { 8, 13, 6 };
    for (int i = 0; i < 3; i++) {
        int h = heights[i];
        if (app.player.state == PLAYER_PLAYING)
            h = 4 + app.vis_level[(i * 5 + 2) % VIS_BARS] * 10 / 255;
        gfx_fill_rect(s, gfx_rect_make(x + i * 5, y + 14 - h, 3, h), color);
    }
}

static void draw_table(struct gfx_surface *s, const struct layout *l)
{
    const struct gfx_font *font = look_font(LOOK_FONT_NORMAL);
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL);
    /* The headings. */
    struct gfx_rect h = l->table_head;
    for (int c = 0; c < COL_COUNT; c++) {
        if (l->col_w[c] == 0)
            continue;
        struct gfx_rect cell = gfx_rect_make(l->col_x[c], h.y, l->col_w[c], h.h);
        bool hot = app.hot == HIT_COLUMN && app.hot_index == c && app.view != VIEW_QUEUE;
        if (hot)
            look_hover(s, gfx_rect_inset(cell, 2), 4, LOOK_HOT);
        bool right = c == COL_TIME || c == COL_YEAR;
        struct gfx_rect text = gfx_rect_make(cell.x + 8, cell.y, cell.w - 24, cell.h);
        gfx_draw_text_in(s, small, text, app.view == VIEW_QUEUE && c == COL_NUMBER ? "" :
                         column_names[c], right ? GFX_ALIGN_RIGHT : GFX_ALIGN_LEFT, LOOK_TEXT_3);
        static const enum sort_column by[COL_COUNT] = { SORT_TRACK, SORT_TITLE, SORT_ARTIST,
                                                        SORT_ALBUM, SORT_YEAR, SORT_TIME,
                                                        SORT_FORMAT };
        if (app.view != VIEW_QUEUE && app.sort == by[c])
            look_chevron(s, cell.x + cell.w - 10.0f, cell.y + cell.h / 2.0f,
                         app.descending ? 1 : 0, LOOK_TEXT_2);
    }
    gfx_draw_hline(s, h.x, h.y + h.h - 1, h.w, LOOK_SEPARATOR);

    struct gfx_rect list = l->list;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, list));
    long first = (long)(app.scroll / ROW_H);
    for (long row = first; row < (long)app.row_count; row++) {
        int32_t y = list.y + (int32_t)((int64_t)row * ROW_H - app.scroll);
        if (y >= list.y + list.h)
            break;
        const struct song *song = row_song(row);
        struct gfx_rect r = gfx_rect_make(list.x, y, list.w, ROW_H);
        bool current = row_is_current(row, song);
        bool playable = song_can_play(song, NULL, 0);
        if (row == app.selected)
            gfx_fill_round_rect(s, gfx_rect_inset(r, 1), 5, LOOK_SELECTION);
        else if (row == app.hover)
            gfx_fill_round_rect(s, gfx_rect_inset(r, 1), 5, LOOK_HOVER);
        else if (row % 2)
            gfx_fill_rect(s, r, gfx_rgba(0xFF, 0xFF, 0xFF, 0x05));
        if (song == NULL)
            continue;
        uint32_t color = !playable ? LOOK_DISABLED : current ? LOOK_ACCENT_HOVER : LOOK_TEXT;
        if (current && row == app.selected)
            color = LOOK_TEXT;
        uint32_t color2 = !playable ? LOOK_DISABLED : current && row != app.selected
                        ? LOOK_ACCENT_HOVER : LOOK_TEXT_2;
        char text[64];
        for (int c = 0; c < COL_COUNT; c++) {
            if (l->col_w[c] == 0)
                continue;
            struct gfx_rect cell = gfx_rect_make(l->col_x[c] + 8, y, l->col_w[c] - 16, ROW_H);
            const char *t = "";
            enum gfx_align align = GFX_ALIGN_LEFT;
            switch (c) {
            case COL_NUMBER:
                if (current && app.player.state != PLAYER_STOPPED) {
                    draw_playing_mark(s, cell.x + 2, y + 8, color);
                    continue;
                }
                if (app.view == VIEW_QUEUE)
                    snprintf(text, sizeof text, "%u", app.rows[row] + 1);
                else if (song->track > 0)
                    snprintf(text, sizeof text, "%u", song->track);
                else
                    text[0] = '\0';
                t = text;
                break;
            case COL_TITLE:  t = song_title(song); break;
            case COL_ARTIST: t = song_artist(song); break;
            case COL_ALBUM:  t = song_album(song); break;
            case COL_YEAR:
                text[0] = '\0';
                if (song->year > 0)
                    snprintf(text, sizeof text, "%u", song->year);
                t = text;
                align = GFX_ALIGN_RIGHT;
                break;
            case COL_TIME:
                text[0] = '\0';
                if (song->duration_ms > 0)
                    format_duration(song->duration_ms, text, sizeof text);
                t = text;
                align = GFX_ALIGN_RIGHT;
                break;
            case COL_FORMAT: {
                /* "M4A (AAC/ALAC)" -> "M4A": the column is narrow. */
                strlcpy(text, format_name((enum audio_format)song->format), sizeof text);
                char *paren = strstr(text, " (");
                if (paren != NULL)
                    *paren = '\0';
                t = text;
                break;
            }
            }
            gfx_draw_text_in(s, c == COL_TITLE ? font : small, cell, t, align,
                             c == COL_TITLE ? color : color2);
        }
    }
    /* Where a dragged queue row would land. */
    if (app.dragging && app.drop_row >= 0) {
        int32_t y = list.y + (int32_t)((int64_t)app.drop_row * ROW_H - app.scroll);
        if (app.drop_row > app.drag_row)
            y += ROW_H;
        gfx_fill_rect(s, gfx_rect_make(list.x, y - 1, list.w, 3), LOOK_ACCENT);
    }
    s->clip = saved;
}

/* ------------------------------------------------------------- tiles -- */

static void draw_tiles(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect list = l->list;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, list));
    int32_t per = l->tiles_per_row;
    int32_t pitch = TILE_H + TILE_GAP;
    long first_row = (long)(app.scroll / pitch);
    for (long t = first_row * per; t < (long)app.tile_count; t++) {
        long row = t / per, col = t % per;
        int32_t x = list.x + (int32_t)col * (TILE_W + TILE_GAP);
        int32_t y = list.y + 8 + (int32_t)((int64_t)row * pitch - app.scroll);
        if (y >= list.y + list.h)
            break;
        size_t gi = app.tiles[t];
        if (gi >= app.group_count)
            continue;
        const struct group *g = &app.groups[gi];
        struct gfx_rect tile = gfx_rect_make(x, y, TILE_W, TILE_H);
        if (t == app.selected)
            gfx_fill_round_rect(s, gfx_rect_inset(tile, -6), 10, LOOK_SELECTION_DIM);
        else if (t == app.hover)
            gfx_fill_round_rect(s, gfx_rect_inset(tile, -6), 10, LOOK_HOVER);
        struct gfx_rect art = gfx_rect_make(x, y, TILE_W, TILE_W);
        const struct song *first = g->first_song < app.lib.count ? &app.lib.songs[g->first_song]
                                                                 : NULL;
        if (app.view == VIEW_ARTISTS) {
            /* Artists: a round tile with the initials. */
            gfx_fill_circle(s, x + TILE_W / 2.0f, y + TILE_W / 2.0f, TILE_W / 2.0f - 4,
                            name_color(g->name));
            char initials[8];
            tags_initials(g->name[0] ? g->name : "?", initials);
            gfx_draw_text_in(s, look_font(LOOK_FONT_TITLE), art, initials, GFX_ALIGN_CENTER,
                             LOOK_TEXT);
        } else if (app.view == VIEW_FOLDERS) {
            gfx_fill_round_rect(s, art, 8, gfx_rgba(0xFF, 0xFF, 0xFF, 0x0C));
            draw_icon(s, ICON_FOLDER, x + (TILE_W - ICON_MAX) / 2, y + (TILE_W - ICON_MAX) / 2,
                      ICON_MAX, gfx_rgb(0xE8, 0xB8, 0x4A));
        } else {
            draw_cover_or_initials(s, art, first, g->name, 8);
        }
        gfx_draw_text_fit(s, look_font(LOOK_FONT_BOLD), x + 2, y + TILE_W + 8,
                          g->name[0] ? g->name : "Unknown", TILE_W - 4, LOOK_TEXT);
        char sub[96];
        if (app.view == VIEW_ALBUMS && g->sub != NULL && g->sub[0])
            strlcpy(sub, g->sub, sizeof sub);
        else
            snprintf(sub, sizeof sub, "%u song%s", g->songs, g->songs == 1 ? "" : "s");
        gfx_draw_text_fit(s, look_font(LOOK_FONT_SMALL), x + 2, y + TILE_W + 28, sub,
                          TILE_W - 4, LOOK_TEXT_3);
    }
    s->clip = saved;
}

static void draw_empty(struct gfx_surface *s, const struct layout *l)
{
    const char *title, *hint;
    char text[MUSIC_PATH_MAX + 160];
    if (app.search_length > 0) {
        title = "Nothing matches the search";
        hint = "Search looks in titles, artists, albums and file names. Esc clears it.";
    } else if (app.view == VIEW_QUEUE) {
        title = "The queue is empty";
        hint = "Double-click a song to play it with the songs around it, or right-click "
               "songs and choose Add to queue.";
    } else if (app.lib.scanning) {
        title = "Looking for music...";
        hint = "Songs appear here as they are found.";
    } else {
        title = "No music yet";
        snprintf(text, sizeof text, "Put MP3, FLAC or WAV files in %s/Music, or add a folder "
                 "with Library folders... (a disk is /disk0, /disk1...).", app.home);
        hint = text;
    }
    struct gfx_rect r = gfx_rect_make(l->body.x + 40, l->body.y + 60, l->body.w - 80, 30);
    gfx_draw_text_in(s, look_font(LOOK_FONT_MEDIUM), r, title, GFX_ALIGN_CENTER, LOOK_TEXT_2);
    gfx_draw_text_wrapped(s, look_font(LOOK_FONT_NORMAL),
                          gfx_rect_make(r.x + 40, r.y + 40, r.w - 80, 80), hint,
                          GFX_ALIGN_CENTER, LOOK_TEXT_3);
}

static void draw_main(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->main, COLOR_MAIN);
    clamp_scroll(l);
    draw_header(s, l);
    if (app.message[0] != '\0')
        draw_message(s, l);
    bool empty = tiles_shown() ? app.tile_count == 0 : app.row_count == 0;
    if (tiles_shown())
        draw_tiles(s, l);
    else
        draw_table(s, l);
    if (empty)
        draw_empty(s, l);
    app.sb.rect = l->scrollbar;
    app.sb.vertical = true;
    app.sb.total = content_height(l);
    app.sb.visible = l->list.h;
    app.sb.position = app.scroll;
    look_scrollbar_draw(s, &app.sb);
}

/* --------------------------------------------------------- the bar -- */

static void draw_visualiser(struct gfx_surface *s, const struct layout *l)
{
    struct gfx_rect r = l->visualiser;
    if (r.w <= 0)
        return;
    gfx_fill_rect(s, r, COLOR_BAR);
    if (app.hot == HIT_VISUALISER)
        look_hover(s, r, 6, LOOK_HOT);
    if (!app.visualiser) {
        gfx_draw_text_in(s, look_font(LOOK_FONT_SMALL), r, "Visualiser off", GFX_ALIGN_CENTER,
                         LOOK_TEXT_3);
        return;
    }
    int32_t bw = r.w / VIS_BARS;
    bool playing = app.player.state == PLAYER_PLAYING;
    for (int i = 0; i < VIS_BARS; i++) {
        int32_t h = 2 + (int32_t)app.vis_level[i] * (r.h - 6) / 255;
        if (!playing)
            h = 2;
        struct gfx_rect bar = gfx_rect_make(r.x + i * bw + 1, r.y + r.h - 3 - h, bw - 2, h);
        uint32_t c = gfx_mix(LOOK_ACCENT, gfx_rgb(0x8E, 0xC8, 0xFF), (uint32_t)(i * 255 / VIS_BARS));
        gfx_fill_rect(s, bar, c);
    }
}

static uint32_t button_flags(enum hit h)
{
    return (app.hot == h ? LOOK_HOT : 0) | (app.pressed == h ? LOOK_DOWN : 0);
}

static void draw_bar(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->bar, COLOR_BAR);
    gfx_draw_hline(s, 0, l->bar.y, l->bar.w, gfx_rgba(0, 0, 0, 0x80));
    gfx_draw_hline(s, 0, l->bar.y + 1, l->bar.w, gfx_rgba(0xFF, 0xFF, 0xFF, 0x0C));
    const struct song *song = current_song();
    const struct gfx_font *font = look_font(LOOK_FONT_NORMAL);

    /* Cover, title, artist. */
    if (song != NULL) {
        draw_cover_or_initials(s, l->cover, song, song_album(song)[0] ? song_album(song)
                                                                       : song_title(song), 6);
        gfx_draw_text_in(s, look_font(LOOK_FONT_BOLD), l->title, song_title(song),
                         GFX_ALIGN_LEFT, LOOK_TEXT);
        char who[TAG_TEXT_MAX * 2 + 8];
        const char *artist = song_artist(song), *album = song_album(song);
        if (artist[0] && album[0])
            snprintf(who, sizeof who, "%s \xC2\xB7 %s", artist, album);
        else
            strlcpy(who, artist[0] ? artist : album, sizeof who);
        gfx_draw_text_in(s, look_font(LOOK_FONT_SMALL), l->artist, who, GFX_ALIGN_LEFT,
                         LOOK_TEXT_3);
    } else {
        gfx_fill_round_rect(s, l->cover, 6, gfx_rgba(0xFF, 0xFF, 0xFF, 0x10));
        draw_icon(s, ICON_NOTE, l->cover.x + 16, l->cover.y + 16, 32, LOOK_TEXT_3);
        gfx_draw_text_in(s, font, l->title, app.no_device ? "No sound device" : "Not playing",
                         GFX_ALIGN_LEFT, LOOK_TEXT_2);
    }

    /* The buttons. */
    bool have = app.queue.count > 0 || app.row_count > 0;
    look_hover(s, l->shuffle, 8, button_flags(HIT_SHUFFLE));
    draw_shuffle(s, gfx_rect_inset(l->shuffle, 4),
                 app.queue.shuffle ? LOOK_ACCENT_HOVER : LOOK_TEXT_2);
    if (app.queue.shuffle)
        gfx_fill_circle(s, l->shuffle.x + l->shuffle.w / 2.0f, l->shuffle.y + l->shuffle.h - 3.0f,
                        2.0f, LOOK_ACCENT_HOVER);
    look_hover(s, l->prev, 8, button_flags(HIT_PREV));
    draw_icon(s, ICON_PREV, l->prev.x + 8, l->prev.y + 8, 18, have ? LOOK_TEXT : LOOK_DISABLED);
    look_hover(s, l->next, 8, button_flags(HIT_NEXT));
    draw_icon(s, ICON_NEXT, l->next.x + 8, l->next.y + 8, 18, have ? LOOK_TEXT : LOOK_DISABLED);
    struct gfx_rect p = l->play;
    uint32_t face = app.pressed == HIT_PLAY ? gfx_rgb(0xD0, 0xD0, 0xD0)
                  : app.hot == HIT_PLAY ? gfx_rgb(0xFF, 0xFF, 0xFF) : gfx_rgb(0xEE, 0xEE, 0xEE);
    gfx_fill_circle(s, p.x + p.w / 2.0f, p.y + p.h / 2.0f, p.w / 2.0f, face);
    bool playing = app.player.state == PLAYER_PLAYING;
    draw_icon(s, playing ? ICON_PAUSE : ICON_PLAY, p.x + 11 + (playing ? 0 : 1), p.y + 11, 18,
              gfx_rgb(0x18, 0x18, 0x18));
    look_hover(s, l->repeat, 8, button_flags(HIT_REPEAT));
    draw_repeat(s, gfx_rect_inset(l->repeat, 2),
                app.queue.repeat != REPEAT_OFF ? LOOK_ACCENT_HOVER : LOOK_TEXT_2,
                app.queue.repeat == REPEAT_ONE);

    /* The seek bar and the times. */
    uint64_t length = 0, position = 0;
    if (app.player.state != PLAYER_STOPPED) {
        length = player_length_ms(&app.player);
        position = player_position_ms(&app.player);
    } else if (!app.ended) {
        position = app.resume_ms;
    }
    if (length == 0 && song != NULL)
        length = song->duration_ms;
    uint32_t permille = length > 0 ? (uint32_t)(position * 1000 / length) : 0;
    if (app.seek_dragging) {
        permille = app.seek_permille;
        position = length * permille / 1000;
    }
    bool can_seek = song != NULL && length > 0;
    look_slider(s, l->seek, permille, button_flags(HIT_SEEK) | (can_seek ? 0 : LOOK_OFF) |
                (app.seek_dragging ? LOOK_DOWN : 0));
    char now[24] = "", total[24] = "";
    if (song != NULL) {
        format_duration((uint32_t)position, now, sizeof now);
        if (length > 0)
            format_duration((uint32_t)length, total, sizeof total);
        else
            strlcpy(total, "--:--", sizeof total);
    }
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL);
    gfx_draw_text_in(s, small, l->time_now, now, GFX_ALIGN_RIGHT, LOOK_TEXT_2);
    gfx_draw_text_in(s, small, l->time_total, total, GFX_ALIGN_LEFT, LOOK_TEXT_2);

    /* Visualiser, mute, volume. */
    draw_visualiser(s, l);
    if (l->mute.w > 0) {
        unsigned off = app.no_device ? LOOK_OFF : 0;
        look_hover(s, l->mute, 8, button_flags(HIT_MUTE));
        uint32_t c = off ? LOOK_DISABLED : LOOK_TEXT;
        draw_icon(s, ICON_SPEAKER, l->mute.x + 4, l->mute.y + 4, 24, c);
        struct gfx_rect waves = gfx_rect_make(l->mute.x + 4, l->mute.y + 4, 24, 24);
        draw_waves(s, waves, c, app.muted || app.no_device, app.volume);
        look_slider(s, l->volume, app.muted ? 0 : app.volume * 10,
                    button_flags(HIT_VOLUME) | off | (app.volume_dragging ? LOOK_DOWN : 0));
        if (app.no_device)
            gfx_draw_text_in(s, small, gfx_rect_make(l->volume.x, l->volume.y + 22,
                                                     l->volume.w, 16),
                             "No sound device", GFX_ALIGN_CENTER, LOOK_TEXT_3);
    }
}

void view_draw(struct gfx_surface *s, const struct layout *l, unsigned dirty)
{
    if (dirty & DIRTY_SIDE)
        draw_side(s, l);
    if (dirty & DIRTY_MAIN)
        draw_main(s, l);
    if (dirty & DIRTY_BAR)
        draw_bar(s, l);
    else if (dirty & DIRTY_VIS)
        draw_visualiser(s, l);
}

/* -------------------------------------------------------- visualiser -- */

/*
 * VIS_BARS bands from 50 Hz to 14 kHz (spaced evenly in pitch), each
 * measured with the Goertzel algorithm - one frequency of a Fourier
 * transform, in integers - over the last 512 samples heard. 20 bands x
 * 512 samples is about 10 000 multiplications, 25 times a second: nothing.
 */
#define VIS_N 512
static int32_t vis_coef[VIS_BARS];          /* 2 cos(w), Q14 */
static bool vis_ready;

void view_update_visualiser(void)
{
    if (!vis_ready) {
        for (int i = 0; i < VIS_BARS; i++) {
            /* 50 Hz * 280^(i / (VIS_BARS - 1)), with exp/log by hand. */
            double f = 50.0, step = 1.0;
            double ratio = 1.345;   /* 280^(1/19) */
            for (int k = 0; k < i; k++)
                step *= ratio;
            f *= step;
            vis_coef[i] = (int32_t)(2.0 * music_cos(2.0 * 3.14159265358979 * f / 48000.0) *
                                    16384.0);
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
    if (changed)
        app_invalidate(DIRTY_VIS);
}

/* ------------------------------------------------------------ pointer -- */

static enum hit hit_test(const struct layout *l, int32_t x, int32_t y, int *index)
{
    *index = 0;
#define IN(r) gfx_rect_contains((r), x, y)
    if (IN(l->search)) return HIT_SEARCH;
    for (int i = 0; i < VIEW_COUNT; i++)
        if (IN(l->nav[i])) {
            *index = i;
            return HIT_NAV;
        }
    if (IN(l->folders_button)) return HIT_FOLDERS_BUTTON;
    if (IN(l->play_all)) return HIT_PLAY_ALL;
    if (IN(l->shuffle_all)) return HIT_SHUFFLE_ALL;
    if (IN(l->back)) return HIT_BACK;
    if (IN(l->clear_queue)) return HIT_CLEAR_QUEUE;
    if (app.sb.total > app.sb.visible && IN(l->scrollbar)) return HIT_SCROLLBAR;
    if (IN(l->table_head)) {
        for (int c = 0; c < COL_COUNT; c++)
            if (l->col_w[c] > 0 && x >= l->col_x[c] && x < l->col_x[c] + l->col_w[c]) {
                *index = c;
                return HIT_COLUMN;
            }
        return HIT_NONE;
    }
    if (IN(l->list)) {
        int64_t at = app.scroll + (y - l->list.y);
        if (tiles_shown()) {
            int64_t pitch = TILE_H + TILE_GAP;
            int64_t row = (at - 8) / pitch, in = (at - 8) % pitch;
            int32_t col = (x - l->list.x) / (TILE_W + TILE_GAP);
            int32_t cx = (x - l->list.x) % (TILE_W + TILE_GAP);
            long t = (long)(row * l->tiles_per_row + col);
            if (at >= 8 && in < TILE_H && cx < TILE_W && col < l->tiles_per_row && t >= 0 &&
                (size_t)t < app.tile_count) {
                *index = (int)t;
                return HIT_TILE;
            }
            return HIT_NONE;
        }
        long row = (long)(at / ROW_H);
        if (row >= 0 && (size_t)row < app.row_count) {
            *index = (int)row;
            return HIT_ROW;
        }
        return HIT_NONE;
    }
    if (IN(l->cover)) return HIT_COVER;
    if (IN(l->title) || IN(l->artist)) return HIT_TITLE;
    if (IN(l->shuffle)) return HIT_SHUFFLE;
    if (IN(l->prev)) return HIT_PREV;
    if (IN(l->play)) return HIT_PLAY;
    if (IN(l->next)) return HIT_NEXT;
    if (IN(l->repeat)) return HIT_REPEAT;
    if (IN(l->seek)) return HIT_SEEK;
    if (IN(l->mute)) return HIT_MUTE;
    if (IN(l->volume)) return HIT_VOLUME;
    if (IN(l->visualiser)) return HIT_VISUALISER;
#undef IN
    return HIT_NONE;
}

static unsigned region_of(enum hit h)
{
    switch (h) {
    case HIT_SEARCH: case HIT_NAV: case HIT_FOLDERS_BUTTON:
        return DIRTY_SIDE;
    case HIT_PLAY_ALL: case HIT_SHUFFLE_ALL: case HIT_BACK: case HIT_CLEAR_QUEUE:
    case HIT_COLUMN: case HIT_ROW: case HIT_TILE: case HIT_SCROLLBAR:
        return DIRTY_MAIN;
    case HIT_NONE:
        return 0;
    default:
        return DIRTY_BAR;
    }
}

static void scroll_by(const struct layout *l, int64_t pixels)
{
    app.scroll += pixels;
    clamp_scroll(l);
    app_invalidate(DIRTY_MAIN);
}

static void seek_to_permille(uint32_t permille)
{
    uint64_t length = app.player.state != PLAYER_STOPPED ? player_length_ms(&app.player) : 0;
    const struct song *s = current_song();
    if (length == 0 && s != NULL)
        length = s->duration_ms;
    if (length > 0)
        cmd_seek_ms(length * permille / 1000);
}

void view_pointer(const struct input_event *e)
{
    struct layout l;
    if (!current_layout(&l))
        return;
    /* A menu or dialog repaints itself when its hover changes; plain
     * moves must not repaint the whole window (that flickered). Button
     * changes may act, so they redraw. */
    if (menu_is_open()) {
        menu_pointer(e);
        if (e->changed)
            app_invalidate(DIRTY_ALL);
        return;
    }
    if (dialog_is_open()) {
        dialog_pointer(e);
        if (e->changed)
            app_invalidate(DIRTY_ALL);
        return;
    }
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool right_down = (e->changed & BUTTON_RIGHT) && (e->buttons & BUTTON_RIGHT);

    /* Drags in progress take the pointer wherever it goes. */
    if (app.seek_dragging) {
        app.seek_permille = look_slider_value_at(l.seek, e->x);
        app_invalidate(DIRTY_BAR);
        if (left_up) {
            app.seek_dragging = false;
            seek_to_permille(app.seek_permille);
        }
        return;
    }
    if (app.volume_dragging) {
        int v = (int)(look_slider_value_at(l.volume, e->x) + 5) / 10;
        if (v != (int)app.volume || app.muted)
            cmd_set_volume(v);
        if (left_up)
            app.volume_dragging = false;
        app_invalidate(DIRTY_BAR);
        return;
    }
    if (app.sb.pressed) {
        if (left_up) {
            app.sb.pressed = false;
        } else {
            app.scroll = look_scrollbar_position_at(&app.sb, e->y - app.scroll_grab);
            clamp_scroll(&l);
        }
        app_invalidate(DIRTY_MAIN);
        return;
    }
    if (app.drag_row >= 0 && (e->buttons & BUTTON_LEFT)) {
        int32_t dy = e->y - app.drag_start_y;
        if (!app.dragging && (dy > 5 || dy < -5))
            app.dragging = true;
        if (app.dragging) {
            int64_t at = app.scroll + (e->y - l.list.y);
            long row = (long)(at / ROW_H);
            if (at < 0)
                row = 0;
            if (row >= (long)app.row_count)
                row = (long)app.row_count - 1;
            app.drop_row = row;
            /* Near the edges: scroll. */
            if (e->y < l.list.y + 10)
                scroll_by(&l, -ROW_H / 2);
            else if (e->y > l.list.y + l.list.h - 10)
                scroll_by(&l, ROW_H / 2);
            app_invalidate(DIRTY_MAIN);
        }
        return;
    }
    if (app.drag_row >= 0 && left_up) {
        if (app.dragging && app.drop_row >= 0 && app.drop_row != app.drag_row &&
            (size_t)app.drag_row < app.row_count && (size_t)app.drop_row < app.row_count)
            cmd_queue_move((long)app.rows[app.drag_row], (long)app.rows[app.drop_row]);
        app.drag_row = -1;
        app.dragging = false;
        app.drop_row = -1;
        app_invalidate(DIRTY_MAIN);
        return;
    }
    if (left_up && app.pressed != HIT_NONE) {
        app.pressed = HIT_NONE;
        app_invalidate(DIRTY_BAR);
    }

    int index;
    enum hit h = hit_test(&l, e->x, e->y, &index);
    long hover = h == HIT_ROW || h == HIT_TILE ? index : -1;
    if (h != app.hot || index != app.hot_index || hover != app.hover) {
        app_invalidate(region_of(app.hot) | region_of(h) | (hover != app.hover ? DIRTY_MAIN : 0));
        app.hot = h;
        app.hot_index = index;
        app.hover = hover;
    }
    /* Track hover over the scroll bar (its thumb grows). */
    enum look_scroll_part part = h == HIT_SCROLLBAR ? look_scrollbar_hit(&app.sb, e->x, e->y)
                                                    : LOOK_SCROLL_NONE;
    if (part != app.sb.hot) {
        app.sb.hot = part;
        app_invalidate(DIRTY_MAIN);
    }

    if (e->wheel != 0) {
        if (h == HIT_VOLUME || h == HIT_MUTE)
            cmd_set_volume((int)app.volume + e->wheel * 5);
        else if (gfx_rect_contains(l.body, e->x, e->y))
            scroll_by(&l, -(int64_t)e->wheel * (tiles_shown() ? 60 : 3 * ROW_H));
        return;
    }

    if (right_down) {
        if (h == HIT_ROW) {
            app.selected = index;
            app_invalidate(DIRTY_MAIN);
            menu_open_for_row(index, e->x, e->y);
        } else if (h == HIT_TILE) {
            app.selected = index;
            app_invalidate(DIRTY_MAIN);
            menu_open_for_tile(index, e->x, e->y);
        }
        return;
    }
    if (!left_down)
        return;

    if (h != HIT_SEARCH && app.search_focused) {
        app.search_focused = false;
        app_invalidate(DIRTY_SIDE);
    }
    uint64_t now = now_ms();
    switch (h) {
    case HIT_SEARCH:
        app.search_focused = true;
        app_invalidate(DIRTY_SIDE);
        break;
    case HIT_NAV:
        app_set_view((enum view)index);
        break;
    case HIT_FOLDERS_BUTTON:
        dialog_folders();
        break;
    case HIT_PLAY_ALL:
        cmd_play_all(false);
        break;
    case HIT_SHUFFLE_ALL:
        cmd_play_all(true);
        break;
    case HIT_BACK:
        cmd_back();
        break;
    case HIT_CLEAR_QUEUE:
        cmd_clear_queue();
        break;
    case HIT_COLUMN:
        cmd_sort((enum column)index);
        break;
    case HIT_ROW: {
        bool twice = app.last_click_row == index && now - app.last_click_ms < 450;
        app.selected = index;
        app.last_click_row = index;
        app.last_click_ms = now;
        app_invalidate(DIRTY_MAIN);
        if (twice) {
            app.last_click_row = -1;
            cmd_play_row(index);
        } else if (app.view == VIEW_QUEUE && app.search_length == 0) {
            app.drag_row = index;
            app.drag_start_y = e->y;
            app.dragging = false;
            app.drop_row = -1;
        }
        break;
    }
    case HIT_TILE:
        app.selected = index;
        cmd_open_group(index);
        break;
    case HIT_SCROLLBAR:
        if (part == LOOK_SCROLL_THUMB) {
            app.sb.pressed = true;
            app.scroll_grab = e->y - look_scrollbar_thumb(&app.sb).y;
        } else if (part == LOOK_SCROLL_PAGE_BACK) {
            scroll_by(&l, -l.list.h);
        } else if (part == LOOK_SCROLL_PAGE_FORWARD) {
            scroll_by(&l, l.list.h);
        }
        break;
    case HIT_COVER:
    case HIT_TITLE:
        if (current_song() != NULL) {
            app_set_view(VIEW_QUEUE);
            for (size_t r = 0; r < app.row_count; r++)
                if ((long)app.rows[r] == app.queue.current) {
                    app.selected = (long)r;
                    view_scroll_to_row((long)r);
                }
        }
        break;
    case HIT_SHUFFLE:
        cmd_toggle_shuffle();
        break;
    case HIT_PREV:
        app.pressed = h;
        cmd_prev();
        break;
    case HIT_PLAY:
        app.pressed = h;
        cmd_play_pause();
        break;
    case HIT_NEXT:
        app.pressed = h;
        cmd_next();
        break;
    case HIT_REPEAT:
        cmd_cycle_repeat();
        break;
    case HIT_SEEK:
        if (current_song() != NULL) {
            app.seek_dragging = true;
            app.seek_permille = look_slider_value_at(l.seek, e->x);
        }
        break;
    case HIT_MUTE:
        cmd_toggle_mute();
        break;
    case HIT_VOLUME:
        if (!app.no_device) {
            app.volume_dragging = true;
            cmd_set_volume((int)(look_slider_value_at(l.volume, e->x) + 5) / 10);
        }
        break;
    case HIT_VISUALISER:
        app.visualiser = !app.visualiser;
        memset(app.vis_level, 0, sizeof app.vis_level);
        break;
    case HIT_NONE:
        break;
    }
    /* Shuffle, repeat and the volume slider rely on this redraw. */
    app_invalidate(DIRTY_BAR);
}
