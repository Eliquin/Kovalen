/*
 * magnify.c - the Magnifier's lens in the desktop (wm/protocol.h, "THE
 * MAGNIFIER"; docs/MAGNIFIER.md).
 *
 * The desktop draws the lens itself, from the picture it has just
 * composed, so no program ever reads the screen: the Magnifier app
 * (/bin/magnifier) only sends on/off, the view's size and the zoom. Each
 * frame that shows the lens:
 *
 *   1. magnify_frame_start (before the damaged rectangles are drawn):
 *      where the lens and its source are for the pointer now; if either
 *      moved, or anything under them changed (a damaged rectangle touches
 *      them), the old lens, the new one and the source are damaged, so
 *      the scene under them is drawn fresh, without the lens;
 *   2. the scene is drawn as always, but without the pointer;
 *   3. magnify_frame_draw: the source's pixels are copied out of the new
 *      frame, magnified into the lens with its outline and label
 *      (lens.c), and the pointer is drawn over it.
 * A frame where nothing touched the lens leaves it as it is on the screen:
 * an idle lens costs nothing, a moving one about a millisecond.
 *
 * Who may turn it on: the same rules 1 and 2 as the on-screen keyboard's
 * (vkeys.c) - the system's /bin/magnifier, this desktop's child, run as
 * the desktop's own account and not as an agent - asked of the kernel at every
 * request (pids are never reused). The lens goes when that program ends,
 * and Super+Esc always takes it away at once (the person in control:
 * docs/AI.md 3.1).
 *
 * The person's keys (K792; protocol.h, THE PERSON'S KEYS): while the lens
 * is on, Super+Plus / Super+Minus and Super+wheel step the zoom and
 * Super+Alt+arrows size the lens, from any window; the Magnifier is told
 * (WM_MAG_PERSON_KEYS) so its sliders follow and it keeps the change.
 */
#include "desktop.h"
#include "lens.h"
#include "magnifier_zoom.h"

_Static_assert(WM_MAG_ZOOM_MIN == 100u && WM_MAG_ZOOM_MAX == 3200u, "lens.c's zoom range");

static struct {
    bool     on;
    int64_t  owner_pid;         /* the Magnifier that turned it on        */
    int32_t  width, height;     /* the view asked for                     */
    uint32_t zoom_pct;
    uint32_t *copy;             /* the source's pixels, taken each frame  */
    uint64_t copy_pixels;       /* what `copy` holds room for             */
    bool     shown;             /* the lens is on the screen at `place`   */
    bool     drawing;           /* this frame draws it (frame_start said) */
    struct lens_place place;    /* where it was last drawn                */
    struct lens_place next;     /* where this frame draws it              */
    uint32_t accent;            /* what it was drawn with                 */
} mag;

static const char *const reason_words[WM_MAG_REASON_COUNT] = {
    [WM_MAG_OK]            = "",
    [WM_MAG_NOT_MAGNIFIER] = "only the system's Magnifier, started from the desktop, may show "
                             "the lens",
    [WM_MAG_NOT_PERSON]    = "it must run as you - not as another account (root, on yours) or an agent",
    [WM_MAG_BAD_SIZE]      = "that size or zoom is out of range",
    [WM_MAG_NO_MEMORY]     = "the desktop has no memory for a lens that big",
    [WM_MAG_PERSON_OFF]    = "you turned it off with Super+Esc",
};

static const char *reason_text(uint32_t reason)
{
    return reason < WM_MAG_REASON_COUNT ? reason_words[reason] : "";
}

/* Rules 1 and 2 (protocol.h): the system's Magnifier, run by the person. */
static uint32_t sender_rule(const struct client *c)
{
    struct process_details d;
    if (process_details(c->pid, &d) < 0)
        return WM_MAG_NOT_MAGNIFIER;    /* gone, or not ours to see */
    if (!(d.flags & PROCESS_DETAIL_SYSTEM) || d.parent_pid != desktop.pid ||
        strcmp(d.path, WM_MAGNIFIER_PROGRAM) != 0)
        return WM_MAG_NOT_MAGNIFIER;
    if ((d.flags & PROCESS_DETAIL_AGENT) || d.uid != desktop.uid)
        return WM_MAG_NOT_PERSON;
    return WM_MAG_OK;
}

static void answer(struct client *c, uint32_t reason)
{
    if (c == NULL)
        return;
    struct wm_ev_magnifier m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_MAGNIFIER;
    m.on = mag.on ? 1u : 0u;
    m.reason = reason < WM_MAG_REASON_COUNT || reason == WM_MAG_PERSON_KEYS
                   ? reason : WM_MAG_NOT_MAGNIFIER;
    m.width = mag.width;
    m.height = mag.height;
    m.zoom_pct = mag.zoom_pct;
    strlcpy(m.text, reason_text(m.reason), sizeof m.text);
    client_send(c, &m, sizeof m, -1);
}

/* The lens away: the next frame draws the scene where it was. */
static void lens_off(void)
{
    mag.on = false;
    mag.owner_pid = 0;
    if (mag.shown)
        damage(mag.place.frame);
    mag.shown = false;
    free(mag.copy);                     /* up to a few MB: not kept idle */
    mag.copy = NULL;
    mag.copy_pixels = 0;
}

static bool size_ok(const struct wm_magnify *m)
{
    return m->width >= WM_MAG_WIDTH_MIN && m->width <= WM_MAG_WIDTH_MAX &&
           m->height >= WM_MAG_HEIGHT_MIN && m->height <= WM_MAG_HEIGHT_MAX &&
           m->zoom_pct >= WM_MAG_ZOOM_MIN && m->zoom_pct <= WM_MAG_ZOOM_MAX;
}

void magnify_request(struct client *c, const struct wm_magnify *m)
{
    uint32_t rule = sender_rule(c);
    if (rule != WM_MAG_OK) {
        answer(c, rule);
        return;
    }
    if (m->on > 1 || (m->on == 1 && !size_ok(m))) {
        answer(c, WM_MAG_BAD_SIZE);
        return;
    }
    if (m->on == 0) {
        lens_off();
        answer(c, WM_MAG_OK);
        return;
    }
    uint64_t need = lens_source_pixels(m->width, m->height, m->zoom_pct);
    if (need > mag.copy_pixels) {
        /* need <= 1200 x 900 (zoom 1x): bounded by the protocol's limits */
        uint32_t *copy = malloc((size_t)need * sizeof *copy);
        if (copy == NULL) {
            answer(c, WM_MAG_NO_MEMORY);    /* the lens as it was */
            return;
        }
        free(mag.copy);
        mag.copy = copy;
        mag.copy_pixels = need;
    }
    mag.on = true;
    mag.owner_pid = c->pid;
    mag.width = m->width;
    mag.height = m->height;
    mag.zoom_pct = m->zoom_pct;
    if (mag.shown)
        damage(mag.place.frame);        /* redrawn at once, new size or zoom */
    answer(c, WM_MAG_OK);
}

/* The lens at a new size or zoom, from the person's keys (K792): checked
 * against the limits, its copy made big enough first (as it stays when
 * that fails), and the Magnifier told. False: nothing changed. */
static bool person_change(int32_t width, int32_t height, uint32_t zoom_pct)
{
    if (!mag.on)
        return false;
    struct wm_magnify want = { .on = 1, .width = width, .height = height, .zoom_pct = zoom_pct };
    if (!size_ok(&want) ||
        (width == mag.width && height == mag.height && zoom_pct == mag.zoom_pct))
        return false;
    uint64_t need = lens_source_pixels(width, height, zoom_pct);
    if (need > mag.copy_pixels) {
        uint32_t *copy = malloc((size_t)need * sizeof *copy);
        if (copy == NULL)
            return false;
        free(mag.copy);
        mag.copy = copy;
        mag.copy_pixels = need;
    }
    mag.width = width;
    mag.height = height;
    mag.zoom_pct = zoom_pct;
    if (mag.shown)
        damage(mag.place.frame);
    answer(client_of(mag.owner_pid), WM_MAG_PERSON_KEYS);
    return true;
}

static int32_t held_to(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

bool magnify_person_zoom(int dir)
{
    if (!mag.on)
        return false;
    (void)person_change(mag.width, mag.height, mag_zoom_next(mag.zoom_pct, dir));
    return true;                        /* the key is the lens's, at an end too */
}

bool magnify_person_size(int32_t dw, int32_t dh)
{
    if (!mag.on)
        return false;
    (void)person_change(held_to(mag.width + dw, WM_MAG_WIDTH_MIN, WM_MAG_WIDTH_MAX),
                        held_to(mag.height + dh, WM_MAG_HEIGHT_MIN, WM_MAG_HEIGHT_MAX),
                        mag.zoom_pct);
    return true;                        /* the key is the lens's, at a limit too */
}

void magnify_client_gone(struct client *c)
{
    if (mag.on && c != NULL && c->pid == mag.owner_pid)
        lens_off();
}

bool magnify_person_off(void)
{
    if (!mag.on)
        return false;
    struct client *owner = client_of(mag.owner_pid);
    lens_off();
    answer(owner, WM_MAG_PERSON_OFF);
    return true;
}

bool magnify_active(void)
{
    return mag.on && mag.copy != NULL;
}

bool magnify_drawing(void)
{
    return mag.drawing;
}

static bool touches(const struct gfx_damage *d, struct gfx_rect r)
{
    for (uint32_t i = 0; i < d->count; i++)
        if (gfx_rect_overlaps(d->rects[i], r))
            return true;
    return false;
}

static bool same_rect(struct gfx_rect a, struct gfx_rect b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

void magnify_frame_start(struct gfx_damage *d)
{
    mag.drawing = false;
    if (!magnify_active())
        return;
    const struct gfx_surface *s = &desktop.display.frame;
    struct lens_place p;
    if (!lens_place(s->width, s->height, desktop.pointer_x, desktop.pointer_y, mag.width,
                    mag.height, mag.zoom_pct, &p))
        return;
    bool moved = !mag.shown || !same_rect(p.frame, mag.place.frame) ||
                 !same_rect(p.source, mag.place.source);
    if (!moved && mag.accent == look.accent && !touches(d, p.frame) && !touches(d, p.source))
        return;                         /* nothing under it changed */
    if (mag.shown)
        damage(mag.place.frame);
    damage(p.frame);
    damage(p.source);
    mag.next = p;
    mag.drawing = true;
}

void magnify_frame_draw(struct gfx_surface *s, const struct gfx_damage *d)
{
    if (!mag.drawing || !magnify_active())
        return;
    mag.drawing = false;
    const struct lens_place *p = &mag.next;
    if ((uint64_t)p->source.w * (uint64_t)p->source.h > mag.copy_pixels)
        return;                         /* can't happen: sized at the request */
    gfx_reset_clip(s);
    for (int32_t y = 0; y < p->source.h; y++)
        memcpy(mag.copy + (int64_t)y * p->source.w,
               s->pixels + (int64_t)(p->source.y + y) * s->stride + p->source.x,
               (size_t)p->source.w * sizeof *mag.copy);
    lens_draw(s, p, mag.zoom_pct, mag.copy, look.accent, look.on_accent, desktop.font_bold);
    mag.place = *p;
    mag.shown = true;
    mag.accent = look.accent;
    /* The pointer over the lens (draw_scene left it out), wherever this
     * frame repaints. */
    for (uint32_t i = 0; i < d->count; i++) {
        gfx_set_clip(s, d->rects[i]);
        wm_cursor_draw(s, desktop.cursor, desktop.pointer_x, desktop.pointer_y);
    }
    gfx_reset_clip(s);
}

void magnify_state(struct magnify_state *out)
{
    out->on = mag.on;
    out->width = mag.width;
    out->height = mag.height;
    out->zoom_pct = mag.zoom_pct;
    out->frame = mag.shown ? mag.place.frame : gfx_rect_make(0, 0, 0, 0);
}
