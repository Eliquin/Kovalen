/*
 * history.c - undo and redo, kept small: tiles, swapped.
 *
 * See "HOW UNDO WORKS" in paint.h for the idea. The details:
 *
 * THE TILE MAPS. While a step is open, `slot` says for every tile of the
 * picture whether it was saved already in this step (and where), so a
 * touch costs one array lookup per tile - a stroke touches the same few
 * tiles hundreds of times. `drawn` lists the tiles a live preview drew
 * since it was last put back. Both maps are sized for the picture when a
 * step opens, and cleaned by walking only the entries that were set.
 *
 * THE SWAP. Undo exchanges each saved tile with the picture's pixels, row
 * by row. Afterwards the picture shows the old state and the step holds
 * the new one, which is what redo needs: redo is the same exchange. No
 * second copy is ever made, and undo/redo cannot fail.
 *
 * MEMORY. When saving a tile fails, or the steps hold more than
 * HISTORY_MAX_BYTES, the redo steps go first, then the oldest undo steps.
 */
#include "paint.h"

#define NO_SLOT     0xFFFFFFFFu
#define TILE_BYTES  ((size_t)TILE * TILE * 4)

void history_init(struct history *h)
{
    memset(h, 0, sizeof *h);
}

static void step_free(struct step *s)
{
    for (size_t i = 0; i < s->count; i++)
        free(s->tiles[i].pixels);
    free(s->tiles);
    if (s->kind == STEP_PICTURE)
        gfx_surface_free(&s->picture);
    memset(s, 0, sizeof *s);
}

/* Drop step i from the list (an old undo step, or a redo step). */
static void drop_step(struct history *h, size_t i)
{
    h->bytes -= h->steps[i].bytes;
    step_free(&h->steps[i]);
    memmove(h->steps + i, h->steps + i + 1, (h->count - i - 1) * sizeof *h->steps);
    h->count--;
    /* Positions after the dropped step move down by one. (Whether the
     * saved state is still reachable is make_room's business.) */
    if (i < h->position)
        h->position--;
    if (i < h->saved_position)
        h->saved_position--;
    if (i < h->written_position)
        h->written_position--;
}

/* Free one step to make room: the newest redo step, else the oldest
 * undo step. False if there is none. */
static bool make_room(struct history *h)
{
    if (h->count > h->position) {
        if (h->saved_position > h->position)
            h->saved_lost = true;
        if (h->written_position > h->position)
            h->written_lost = true;
        drop_step(h, h->count - 1);
        return true;
    }
    if (h->count > 0) {
        if (h->saved_position == 0)
            h->saved_lost = true;           /* the saved state goes with it */
        if (h->written_position == 0)
            h->written_lost = true;
        drop_step(h, 0);
        return true;
    }
    return false;
}

static void drop_all(struct history *h)
{
    for (size_t i = 0; i < h->count; i++)
        step_free(&h->steps[i]);
    h->count = h->position = 0;
    h->bytes = 0;
}

void history_clear(struct history *h)
{
    h->edits++;
    drop_all(h);
    if (h->open)
        step_free(&h->current);
    h->open = false;
    h->saved_position = 0;
    h->saved_lost = false;
    h->written_position = 0;
    h->written_lost = true;             /* a written state was another picture's */
    h->lost = false;
}

void history_free(struct history *h)
{
    history_clear(h);
    free(h->steps);
    free(h->slot);
    free(h->drawn);
    free(h->drawn_bit);
    memset(h, 0, sizeof *h);
}

/* ------------------------------------------------------ a step's life -- */

int history_begin(struct history *h, const struct gfx_surface *img, const char *name, bool live)
{
    if (h->open)
        history_commit(h);                  /* (a caller forgot: keep it) */
    int32_t tx = (img->width + TILE - 1) >> TILE_SHIFT;
    int32_t ty = (img->height + TILE - 1) >> TILE_SHIFT;
    if (tx != h->tiles_x || ty != h->tiles_y || h->slot == NULL) {
        size_t n = (size_t)tx * (size_t)ty;
        uint32_t *slot = paint_malloc(n * sizeof *slot);
        uint32_t *drawn = paint_malloc(n * sizeof *drawn);
        uint8_t *bit = paint_malloc(n);
        if (slot == NULL || drawn == NULL || bit == NULL) {
            free(slot);
            free(drawn);
            free(bit);
            return -ENOMEM;
        }
        free(h->slot);
        free(h->drawn);
        free(h->drawn_bit);
        h->slot = slot;
        h->drawn = drawn;
        h->drawn_bit = bit;
        h->tiles_x = tx;
        h->tiles_y = ty;
        memset(slot, 0xFF, n * sizeof *slot);
        memset(bit, 0, n);
    }
    memset(&h->current, 0, sizeof h->current);
    h->current.kind = STEP_TILES;
    h->current.width = img->width;
    h->current.height = img->height;
    strlcpy(h->current.name, name, sizeof h->current.name);
    h->picture = img;
    h->drawn_count = 0;
    h->open = true;
    h->lost = false;
    h->live = live;
    return 0;
}

/* The pixels of tile `index` of img: where, and how big (edge tiles are
 * cut off by the picture's edge). */
static uint32_t *tile_origin(const struct gfx_surface *img, int32_t tiles_x, uint32_t index,
                             int32_t *w, int32_t *h)
{
    int32_t tx = (int32_t)(index % (uint32_t)tiles_x), ty = (int32_t)(index / (uint32_t)tiles_x);
    int32_t x = tx << TILE_SHIFT, y = ty << TILE_SHIFT;
    *w = img->width - x < TILE ? img->width - x : TILE;
    *h = img->height - y < TILE ? img->height - y : TILE;
    return img->pixels + (size_t)y * img->stride + x;
}

/* Save tile `index` into the open step. */
static int save_tile(struct history *h, const struct gfx_surface *img, uint32_t index)
{
    struct step *s = &h->current;
    if (s->count == s->capacity) {
        size_t capacity = s->capacity ? s->capacity * 2 : 16;
        struct tile_copy *tiles = NULL;
        while ((tiles = paint_malloc(capacity * sizeof *tiles)) == NULL)
            if (!make_room(h))
                return -ENOMEM;
        if (s->count > 0)
            memcpy(tiles, s->tiles, s->count * sizeof *tiles);
        free(s->tiles);
        s->tiles = tiles;
        s->capacity = capacity;
    }
    uint32_t *pixels;
    while ((pixels = paint_malloc(TILE_BYTES)) == NULL)
        if (!make_room(h))
            return -ENOMEM;
    int32_t w, rows;
    const uint32_t *from = tile_origin(img, h->tiles_x, index, &w, &rows);
    for (int32_t y = 0; y < rows; y++)
        memcpy(pixels + (size_t)y * TILE, from + (size_t)y * img->stride, (size_t)w * 4);
    s->tiles[s->count].index = index;
    s->tiles[s->count].pixels = pixels;
    h->slot[index] = (uint32_t)s->count;
    s->count++;
    s->bytes += TILE_BYTES + sizeof(struct tile_copy);
    /* Over the budget: the oldest steps make way. */
    while (h->bytes + s->bytes > HISTORY_MAX_BYTES && h->count > 0)
        make_room(h);
    return 0;
}

int history_touch(struct history *h, const struct gfx_surface *img, struct gfx_rect r)
{
    if (!h->open)
        return 0;
    r = gfx_rect_intersect(r, gfx_surface_rect(img));
    if (gfx_rect_empty(r))
        return 0;
    int32_t tx0 = r.x >> TILE_SHIFT, tx1 = (r.x + r.w - 1) >> TILE_SHIFT;
    int32_t ty0 = r.y >> TILE_SHIFT, ty1 = (r.y + r.h - 1) >> TILE_SHIFT;
    for (int32_t ty = ty0; ty <= ty1; ty++) {
        for (int32_t tx = tx0; tx <= tx1; tx++) {
            uint32_t index = (uint32_t)(ty * h->tiles_x + tx);
            if (h->slot[index] == NO_SLOT) {
                int err = save_tile(h, img, index);
                if (err < 0)
                    return err;
            }
            if (h->live && !h->drawn_bit[index]) {
                h->drawn_bit[index] = 1;
                h->drawn[h->drawn_count++] = index;
            }
        }
    }
    return 0;
}

uint32_t history_original(const struct history *h, const struct gfx_surface *img, int32_t x,
                          int32_t y)
{
    if (x < 0 || y < 0 || x >= img->width || y >= img->height)
        return 0;
    if (h != NULL && h->open) {
        uint32_t index = (uint32_t)((y >> TILE_SHIFT) * h->tiles_x + (x >> TILE_SHIFT));
        uint32_t slot = h->slot[index];
        if (slot != NO_SLOT)
            return h->current.tiles[slot].pixels[(y & (TILE - 1)) * TILE + (x & (TILE - 1))];
    }
    return img->pixels[(size_t)y * img->stride + x];
}

/* Copy saved tile t back into the picture. */
static void put_back(const struct history *h, struct gfx_surface *img, const struct tile_copy *t)
{
    int32_t w, rows;
    uint32_t *to = tile_origin(img, h->tiles_x, t->index, &w, &rows);
    for (int32_t y = 0; y < rows; y++)
        memcpy(to + (size_t)y * img->stride, t->pixels + (size_t)y * TILE, (size_t)w * 4);
}

void history_restore_drawn(struct history *h, struct gfx_surface *img)
{
    if (!h->open)
        return;
    for (size_t i = 0; i < h->drawn_count; i++) {
        uint32_t index = h->drawn[i];
        put_back(h, img, &h->current.tiles[h->slot[index]]);
        h->drawn_bit[index] = 0;
    }
    h->drawn_count = 0;
}

/* Close the open step's maps (the step itself is kept or freed by the
 * caller). */
static void close_maps(struct history *h)
{
    for (size_t i = 0; i < h->current.count; i++)
        h->slot[h->current.tiles[i].index] = NO_SLOT;
    for (size_t i = 0; i < h->drawn_count; i++)
        h->drawn_bit[h->drawn[i]] = 0;
    h->drawn_count = 0;
    h->open = false;
}

/*
 * NO-OP STEPS (L7). A step can save tiles whose pixels end up as they
 * were: a paste deleted again, a selection moved and dropped back in its
 * place, a stroke over the same colour. Before a step is kept, its tiles
 * equal to the picture's are dropped; a step left with none is not a
 * change at all (no "Undo", no "*"). The cost is one compare of the
 * step's own tiles, less than saving them was.
 */
static void drop_unchanged(struct history *h, struct step *s)
{
    const struct gfx_surface *img = h->picture;
    if (img == NULL || img->width != s->width || img->height != s->height)
        return;
    size_t kept = 0;
    for (size_t i = 0; i < s->count; i++) {
        int32_t w, rows;
        const uint32_t *at = tile_origin(img, h->tiles_x, s->tiles[i].index, &w, &rows);
        bool same = true;
        for (int32_t y = 0; y < rows && same; y++)
            same = memcmp(at + (size_t)y * img->stride, s->tiles[i].pixels + (size_t)y * TILE,
                          (size_t)w * 4) == 0;
        if (same) {
            free(s->tiles[i].pixels);
            s->bytes -= TILE_BYTES + sizeof(struct tile_copy);
        } else {
            s->tiles[kept++] = s->tiles[i];
        }
    }
    s->count = kept;
}

/* Put step s on the list as the newest undo step (it is moved in). */
static void push(struct history *h, struct step *s)
{
    /* A new change makes the redo steps meaningless. */
    while (h->count > h->position)
        make_room(h);
    if (h->count == h->capacity) {
        size_t capacity = h->capacity ? h->capacity * 2 : 32;
        struct step *steps = NULL;
        while ((steps = paint_malloc(capacity * sizeof *steps)) == NULL)
            if (!make_room(h))
                break;
        if (steps == NULL) {
            /* Not even the list can grow: this change can't be undone. */
            step_free(s);
            h->saved_lost = true;
            h->written_lost = true;
            h->edits++;
            return;
        }
        if (h->count > 0)
            memcpy(steps, h->steps, h->count * sizeof *steps);
        free(h->steps);
        h->steps = steps;
        h->capacity = capacity;
    }
    h->steps[h->count++] = *s;
    h->position = h->count;
    h->bytes += s->bytes;
    h->edits++;
    memset(s, 0, sizeof *s);
    while (h->count > HISTORY_MAX_STEPS ||
           (h->bytes > HISTORY_MAX_BYTES && h->count > 1))
        make_room(h);
}

void history_commit(struct history *h)
{
    if (!h->open)
        return;
    close_maps(h);
    if (h->lost) {
        /* Some of this change was drawn without its tiles saved: it can't
         * be undone, and the older steps would undo into a wrong picture. */
        step_free(&h->current);
        drop_all(h);
        h->saved_lost = true;
        h->written_lost = true;
        h->lost = false;
        h->edits++;
        return;
    }
    drop_unchanged(h, &h->current);
    if (h->current.count == 0) {
        step_free(&h->current);             /* nothing changed */
        return;
    }
    push(h, &h->current);
}

void history_cancel(struct history *h, struct gfx_surface *img)
{
    if (!h->open)
        return;
    for (size_t i = 0; i < h->current.count; i++)
        put_back(h, img, &h->current.tiles[i]);
    close_maps(h);
    step_free(&h->current);
    h->lost = false;
}

void history_replace_picture(struct history *h, struct gfx_surface *img,
                             struct gfx_surface *next, const char *name)
{
    if (h->open)
        history_commit(h);
    struct step s;
    memset(&s, 0, sizeof s);
    s.kind = STEP_PICTURE;
    strlcpy(s.name, name, sizeof s.name);
    s.picture = *img;
    s.width = next->width;
    s.height = next->height;
    s.bytes = (size_t)img->width * (size_t)img->height * 4;
    *img = *next;
    memset(next, 0, sizeof *next);
    push(h, &s);
}

/* ------------------------------------------- the person's steps kept -- */

/*
 * AGENTS' STEPS (M2, docs/AI.md 3.1). A change an agent makes must not
 * push the person's older steps out of the history (make_room drops the
 * oldest undo steps when the list is over HISTORY_MAX_STEPS or
 * HISTORY_MAX_BYTES): the person could then never get back the picture
 * from before. So before an agent's change the caller asks whether a
 * step of `step_bytes` would fit beside every undo step there is now -
 * the redo steps go anyway, as with any new change. Memory running out
 * (paint_malloc failing) can still drop steps, as for the person's own
 * changes: that is not the agent's doing and keeps Paint running.
 */
bool history_keeps_undo(const struct history *h, size_t step_bytes)
{
    size_t undo = 0;
    for (size_t i = 0; i < h->position; i++)
        undo += h->steps[i].bytes;
    if (h->position + 1 > HISTORY_MAX_STEPS)
        return false;
    return h->position == 0 || undo + step_bytes <= HISTORY_MAX_BYTES;
}

size_t history_rect_bytes(const struct history *h, const struct gfx_surface *img,
                          struct gfx_rect r)
{
    r = gfx_rect_intersect(r, gfx_surface_rect(img));
    if (gfx_rect_empty(r))
        return 0;
    int32_t tx0 = r.x >> TILE_SHIFT, tx1 = (r.x + r.w - 1) >> TILE_SHIFT;
    int32_t ty0 = r.y >> TILE_SHIFT, ty1 = (r.y + r.h - 1) >> TILE_SHIFT;
    /* With a step open for this picture, the tiles it saved already cost
     * nothing more. */
    bool maps = h->open && h->slot != NULL &&
                h->tiles_x == ((img->width + TILE - 1) >> TILE_SHIFT);
    size_t tiles = 0;
    for (int32_t ty = ty0; ty <= ty1; ty++)
        for (int32_t tx = tx0; tx <= tx1; tx++)
            if (!maps || h->slot[(uint32_t)(ty * h->tiles_x + tx)] == NO_SLOT)
                tiles++;
    return tiles * (TILE_BYTES + sizeof(struct tile_copy));
}

/* ------------------------------------------------------- undo / redo -- */

/* Exchange step s's saved pixels with the picture's. */
static void swap_step(struct step *s, struct gfx_surface *img)
{
    if (s->kind == STEP_PICTURE) {
        struct gfx_surface t = *img;
        *img = s->picture;
        s->picture = t;
        return;
    }
    /* Tiles were numbered for a picture of s->width x s->height - which
     * is the picture's size now, since steps are undone in order. */
    int32_t tiles_x = (s->width + TILE - 1) >> TILE_SHIFT;
    if (img->width != s->width || img->height != s->height)
        abort_with("paint: undo step does not match the picture's size");
    for (size_t i = 0; i < s->count; i++) {
        int32_t w, rows;
        uint32_t *at = tile_origin(img, tiles_x, s->tiles[i].index, &w, &rows);
        uint32_t *saved = s->tiles[i].pixels;
        for (int32_t y = 0; y < rows; y++) {
            uint32_t *a = at + (size_t)y * img->stride, *b = saved + (size_t)y * TILE;
            for (int32_t x = 0; x < w; x++) {
                uint32_t t = a[x];
                a[x] = b[x];
                b[x] = t;
            }
        }
    }
}

int history_undo(struct history *h, struct gfx_surface *img)
{
    if (h->open)
        history_commit(h);
    if (h->position == 0)
        return 1;
    swap_step(&h->steps[h->position - 1], img);
    h->position--;
    h->edits++;
    return 0;
}

int history_redo(struct history *h, struct gfx_surface *img)
{
    if (h->open)
        history_commit(h);
    if (h->position >= h->count)
        return 1;
    swap_step(&h->steps[h->position], img);
    h->position++;
    h->edits++;
    return 0;
}

bool history_can_undo(const struct history *h)
{
    return h->position > 0;
}

bool history_can_redo(const struct history *h)
{
    return h->position < h->count;
}

const char *history_undo_name(const struct history *h)
{
    return h->position > 0 ? h->steps[h->position - 1].name : "";
}

const char *history_redo_name(const struct history *h)
{
    return h->position < h->count ? h->steps[h->position].name : "";
}

void history_mark_saved(struct history *h)
{
    h->saved_position = h->position;
    h->saved_lost = false;
}

void history_mark_written(struct history *h)
{
    h->written_position = h->position;
    h->written_lost = false;
}

void history_mark_saved_written(struct history *h)
{
    h->saved_position = h->written_position;
    h->saved_lost = h->written_lost;
}

bool history_modified(const struct history *h)
{
    return h->saved_lost || h->saved_position != h->position ||
           (h->open && h->current.count > 0);
}
