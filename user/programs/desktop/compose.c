/*
 * compose.c - building the picture on the screen, on a steady clock.
 *
 * DAMAGE
 * Every change anywhere ends in damage(rect). At each frame, compose
 * repaints each damaged rectangle COMPLETELY, from the bottom up:
 *
 *     wallpaper -> windows (bottom to top) ->
 *     snap preview -> taskbar -> pop-up -> statistics -> mouse pointer
 *
 * and, while the Magnifier is on, its lens over all of it with the
 * pointer on top (magnify.c, which says how it keeps that cheap)
 *
 * and while Snip's capture screen is up, that instead of all of it: the
 * frozen screen, dimmed, with the part being chosen (snip.c)
 *
 * with the drawing clipped to that rectangle (every gfx function
 * respects the clip), then presents just those rectangles. The damage
 * list (gfx/damage.h) merges overlapping and nearby rectangles, so a
 * dragged window costs one or two repaints, not hundreds - and one
 * window's change never repaints or copies the rest of the screen.
 *
 * Painting everything in order is what makes see-through glass easy:
 * when a frame is blended, whatever is behind it is already there.
 *
 * THE FRAME CLOCK
 * A screen shows a new picture `refresh` times a second (60 on most
 * laptops; the display mode may say otherwise - abi/display.h). Drawing
 * more often than that is wasted work: those frames are never seen. So
 * time is cut into SLOTS of one period (16.67 ms at 60 Hz), counted from
 * the first frame, and at most one frame is composed per slot:
 *   - something changes in a slot that has had no frame yet (the screen
 *     was idle): compose at once - a key press shows without waiting;
 *   - something changes in a slot that already had its frame: wait for
 *     the start of the next slot (a precise absolute sleep, SYS_CLOCK).
 * Nothing changing means no frames and no wake-ups at all. A program
 * that animates gets its callbacks at the slot starts, presents within
 * the slot and is shown at the next slot start: a steady rhythm, one
 * frame per refresh, whatever its own speed.
 *
 * FRAME CALLBACKS (WM_FRAME / WM_EV_FRAME, wm/protocol.h)
 * After each frame, every window that asked and can be seen gets one
 * WM_EV_FRAME: the frame's number, the moment it reached the
 * framebuffer, the period and when the next frame will be composed.
 * A program that is slow to read its messages can't hold anything up:
 * the callback waits in its backlog like any message (main.c), and it
 * gets no second one until it asks again.
 *
 * TEARING - HONESTLY
 * With a firmware framebuffer there is no "vertical blank" signal: the
 * screen reads the framebuffer from top to bottom all the time, and we
 * can't know where it is. A copy that runs while the scan passes through
 * the changed area shows the top of the new picture over the bottom of
 * the old one for one refresh (a "tear"). What is done to keep it rare
 * and small: only the damaged rectangles are copied (most frames copy
 * a few percent of the screen, in well under a millisecond, so the scan
 * seldom meets them); the rectangles are sent in top-to-bottom order and
 * the kernel copies them as ONE downward sweep, row by row across all of
 * them (proc/syscall_display.c), so a frame can tear at most once instead
 * of once per rectangle; and frames come at a steady rate, so an
 * animation never shows two half-frames of different ages. A full-screen
 * change (dragging a maximized window) can still tear on real hardware.
 *
 * STATISTICS
 * Each frame's drawing and copying time, how late after its slot it
 * started, its pixels, and the slots that were missed are kept here. Super+F
 * (or `desktop --stats`) shows them in a box in the corner; WM_GET_STATS
 * hands them to programs (wmtest checks with them that a one-window
 * change copies only that window's rectangle).
 */
#include "desktop.h"

/* How many recent frames the averages and maxima cover. */
#define RECENT          64
/* The overlay is redrawn this often (not every frame: it would keep the
 * screen busy just to show that it is busy). */
#define OVERLAY_MS      500
#define OVERLAY_W       300
#define OVERLAY_H       104

static struct {
    uint64_t period_ns;
    uint64_t anchor;            /* slot 0 starts here (the first frame)   */
    bool     started;
    uint64_t last_slot;         /* the slot of the last frame             */
    uint64_t pending_since;     /* when the first change after the last
                                   frame came (0: none yet)              */
    uint64_t waiting_for;       /* compose_due promised this slot start   */

    uint64_t frames, missed, pixels, callbacks;
    uint64_t last_time, last_pixels;
    uint64_t compose_ns[RECENT], copy_ns[RECENT], late_ns[RECENT];
    unsigned recent;            /* entries written (all of them once >= RECENT) */

    /* For the overlay's per-second rates. */
    uint64_t overlay_at;        /* uptime_ms of the last overlay redraw   */
    uint64_t overlay_frames, overlay_callbacks;
    uint32_t fps, callbacks_per_second;
} clock;

void damage(struct gfx_rect r)
{
    struct gfx_damage *d = &desktop.display.damage;
    bool was_empty = gfx_damage_empty(d);
    gfx_damage_add(d, r);
    if (was_empty && !gfx_damage_empty(d) && clock.pending_since == 0)
        clock.pending_since = desktop.now_ns != 0 ? desktop.now_ns : uptime_ns();
}

void damage_all(void)
{
    damage(gfx_surface_rect(&desktop.display.frame));
}

struct gfx_rect work_area(void)
{
    return desktop.work;
}

/* ------------------------------------------------------- visibility -- */

/* Does `outer` contain all of `inner`? */
static bool rect_covers(struct gfx_rect outer, struct gfx_rect inner)
{
    return inner.x >= outer.x && inner.y >= outer.y &&
           inner.x + inner.w <= outer.x + outer.w &&
           inner.y + inner.h <= outer.y + outer.h;
}

/* Does w's contents hide everything of `r` beneath it? A bare window's
 * contents don't: its rounded corners and the gap between its parts are
 * see-through (audit 15, r4 X10 - taking them as opaque left stale or
 * missing pixels there, and called a window under one hidden). */
bool window_hides(const struct window *w, struct gfx_rect r)
{
    return !w->minimized && !w->bare && rect_covers(window_content(w), r);
}

bool window_visible(const struct window *w)
{
    if (w == NULL || !w->used || w->minimized)
        return false;
    struct gfx_rect frame = gfx_rect_intersect(w->frame, gfx_surface_rect(&desktop.display.frame));
    if (gfx_rect_empty(frame))
        return false;
    /* Entirely under the (opaque) contents of one window above it? */
    bool above = false;
    for (int i = 0; i < stack_count; i++) {
        if (stack[i] == w) {
            above = true;
            continue;
        }
        if (above && window_hides(stack[i], frame))
            return false;
    }
    return true;
}

/* WM_EV_PRESENTED to every window whose present is waiting for it. */
static bool send_acks(void)
{
    bool sent = false;
    for (int i = 0; i < stack_count; i++) {
        struct window *w = stack[i];
        if (!w->ack_due || w->client == NULL)
            continue;
        w->ack_due = false;
        struct wm_ev_presented m = { { WM_EV_PRESENTED, w->id }, w->ack_serial, 0 };
        client_send(w->client, &m, sizeof m, -1);
        sent = true;
    }
    return sent;
}

/*
 * A present that damaged nothing (its window minimized, covered or off
 * the screen, or an older serial) has no frame coming to carry its
 * acknowledgement: answer it now (audit 15, r4 X9). Waiting for some
 * unrelated frame held the program up to the library's 1 s time-out.
 * With a frame pending, that frame sends it (after the pixels are shown).
 */
bool compose_ack_idle(void)
{
    return !compose_pending() && send_acks();
}

/* ------------------------------------------------------------ the clock -- */

void compose_init(void)
{
    /* [display] refresh_hz in desktop.conf wins (for a screen whose
     * EDID is missing or wrong); else what the kernel read from the EDID. */
    struct display_info info;
    uint32_t mhz = 0;
    if (display_info(&info) == 0)
        mhz = info.refresh_mhz;
    int64_t hz = settings_get_int(desktop.settings, "display", "refresh_hz", 0);
    if (hz >= 20 && hz <= 500)
        mhz = (uint32_t)hz * 1000;
    /* Sanity: 20-500 Hz. Anything else is a misreading; use 60. */
    if (mhz < 20000 || mhz > 500000)
        mhz = REFRESH_DEFAULT_MHZ;
    desktop.refresh_mhz = mhz;
    clock.period_ns = 1000000000000ull / mhz;
}

static uint64_t slot_of(uint64_t t)
{
    return t <= clock.anchor ? 0 : (t - clock.anchor) / clock.period_ns;
}

static uint64_t slot_start(uint64_t slot)
{
    return clock.anchor + slot * clock.period_ns;
}

/* A window waiting for its callback that can be seen. */
static bool callback_due(void)
{
    for (int i = 0; i < stack_count; i++)
        if (stack[i]->frame_wanted && window_visible(stack[i]))
            return true;
    return false;
}

bool compose_pending(void)
{
    return !gfx_damage_empty(&desktop.display.damage) || callback_due();
}

uint64_t compose_due(uint64_t now)
{
    if (!clock.started || slot_of(now) > clock.last_slot) {
        clock.waiting_for = 0;
        return now;                     /* this slot has had no frame yet */
    }
    clock.waiting_for = slot_start(clock.last_slot + 1);
    return clock.waiting_for;
}

void compose_frame_wanted(struct window *w)
{
    w->frame_wanted = true;
    if (clock.pending_since == 0 && window_visible(w))
        clock.pending_since = desktop.now_ns != 0 ? desktop.now_ns : uptime_ns();
}

/* ---------------------------------------------------------- the overlay -- */

static struct gfx_rect overlay_rect(void)
{
    struct gfx_rect work = desktop.work;
    return gfx_rect_make(work.x + work.w - OVERLAY_W - 12, work.y + work.h - OVERLAY_H - 12,
                         OVERLAY_W, OVERLAY_H);
}

void stats_overlay_toggle(void)
{
    desktop.stats_overlay = !desktop.stats_overlay;
    clock.overlay_at = desktop.now;
    clock.overlay_frames = clock.frames;
    clock.overlay_callbacks = clock.callbacks;
    damage(overlay_rect());
}

/* The average and the largest of the recent values. */
static void recent_numbers(const uint64_t *values, uint64_t *average, uint64_t *largest)
{
    unsigned n = clock.recent < RECENT ? clock.recent : RECENT;
    uint64_t sum = 0, max = 0;
    for (unsigned i = 0; i < n; i++) {
        sum += values[i];
        if (values[i] > max)
            max = values[i];
    }
    *average = n > 0 ? sum / n : 0;
    *largest = max;
}

/* "2.31" for 2 310 000 ns. */
static void format_ms(char *out, size_t size, uint64_t ns)
{
    uint64_t us = ns / 1000;
    snprintf(out, size, "%lu.%02lu", (unsigned long)(us / 1000),
             (unsigned long)(us % 1000 / 10));
}

static void draw_overlay(struct gfx_surface *s)
{
    if (!desktop.stats_overlay)
        return;
    struct gfx_rect r = overlay_rect();
    if (gfx_rect_empty(gfx_rect_intersect(r, s->clip)))
        return;
    gfx_fill_round_rect(s, r, 8, gfx_rgba(0x10, 0x10, 0x10, 0xD8));
    gfx_draw_round_rect(s, r, 8, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
    uint64_t compose_avg, compose_max, copy_avg, copy_max, late_avg, late_max;
    recent_numbers(clock.compose_ns, &compose_avg, &compose_max);
    recent_numbers(clock.copy_ns, &copy_avg, &copy_max);
    recent_numbers(clock.late_ns, &late_avg, &late_max);
    char a[16], b[16], line[96];
    int32_t x = r.x + 12, y = r.y + 8, w = r.w - 24;
    const struct gfx_font *f = desktop.font_small;
    snprintf(line, sizeof line, "%u.%02u Hz screen   %u frames/s", desktop.refresh_mhz / 1000,
             desktop.refresh_mhz % 1000 / 10, clock.fps);
    gfx_draw_text_fit(s, desktop.font_bold, x, y, line, w, FLAT_TEXT);
    y += desktop.font_bold->line_height + 4;
    format_ms(a, sizeof a, compose_avg);
    format_ms(b, sizeof b, compose_max);
    snprintf(line, sizeof line, "Frame time %s ms average, %s ms worst", a, b);
    gfx_draw_text_fit(s, f, x, y, line, w, FLAT_TEXT_DIM);
    y += f->line_height + 2;
    format_ms(a, sizeof a, copy_avg);
    format_ms(b, sizeof b, late_max);
    snprintf(line, sizeof line, "Copy to screen %s ms, wake-up late %s ms", a, b);
    gfx_draw_text_fit(s, f, x, y, line, w, FLAT_TEXT_DIM);
    y += f->line_height + 2;
    uint64_t screen = (uint64_t)desktop.width * (uint64_t)desktop.height;
    uint64_t permille = screen > 0 ? clock.last_pixels * 1000 / screen : 0;
    snprintf(line, sizeof line, "Last frame %lu.%lu%% of the screen, missed %lu",
             (unsigned long)(permille / 10), (unsigned long)(permille % 10),
             (unsigned long)clock.missed);
    gfx_draw_text_fit(s, f, x, y, line, w, FLAT_TEXT_DIM);
    y += f->line_height + 2;
    snprintf(line, sizeof line, "Frame callbacks %u/s, %lu frames in all",
             clock.callbacks_per_second, (unsigned long)clock.frames);
    gfx_draw_text_fit(s, f, x, y, line, w, FLAT_TEXT_DIM);
}

uint64_t stats_tick(void)
{
    if (!desktop.stats_overlay)
        return UINT64_MAX;
    uint64_t age = desktop.now - clock.overlay_at;
    if (age < OVERLAY_MS)
        return OVERLAY_MS - age;
    uint64_t ms = age > 0 ? age : 1;
    clock.fps = (uint32_t)((clock.frames - clock.overlay_frames) * 1000 / ms);
    clock.callbacks_per_second = (uint32_t)((clock.callbacks - clock.overlay_callbacks) * 1000 / ms);
    clock.overlay_at = desktop.now;
    clock.overlay_frames = clock.frames;
    clock.overlay_callbacks = clock.callbacks;
    damage(overlay_rect());
    return OVERLAY_MS;
}

void compose_stats(struct wm_ev_stats *out)
{
    memset(out, 0, sizeof *out);
    out->header.type = WM_EV_STATS;
    out->refresh_mhz = desktop.refresh_mhz;
    out->period_ns = clock.period_ns;
    out->frames = clock.frames;
    out->missed = clock.missed;
    out->last_frame = clock.frames;
    out->last_time_ns = clock.last_time;
    out->last_pixels = clock.last_pixels;
    out->pixels = clock.pixels;
    out->screen_pixels = (uint64_t)desktop.width * (uint64_t)desktop.height;
    uint64_t largest;
    recent_numbers(clock.compose_ns, &out->compose_ns_avg, &out->compose_ns_max);
    recent_numbers(clock.copy_ns, &out->copy_ns_avg, &largest);
    uint64_t average;
    recent_numbers(clock.late_ns, &average, &out->late_ns_max);
    out->callbacks = clock.callbacks;
}

/* ------------------------------------------------------------ compose -- */

static void draw_snap_preview(struct gfx_surface *s)
{
    struct gfx_rect r = windows_snap_preview();
    if (gfx_rect_empty(r))
        return;
    r = gfx_rect_inset(r, -6);
    if (desktop.layout == LAYOUT_PANTHEON) {
        /* Flat: the accent colour, see-through, with a firm edge. */
        gfx_fill_round_rect(s, r, 10, gfx_rgba(0x2D, 0x7D, 0xD2, 0x48));
        gfx_draw_round_rect(s, r, 10, 2, gfx_rgba(0x5A, 0x9E, 0xE6, 0xC0));
        return;
    }
    fill_round_gradient(s, r, 6, gfx_rgba(0xD8, 0xEC, 0xFF, 0x60), gfx_rgba(0x90, 0xC0, 0xF0, 0x40));
    gfx_draw_round_rect(s, r, 6, 1, gfx_rgba(255, 255, 255, 0xB0));
    gfx_draw_round_rect(s, gfx_rect_inset(r, 1), 7, 1, gfx_rgba(0, 0x20, 0x50, 0x80));
}

/*
 * Everything, bottom to top, within s's clip rectangle.
 *
 * Painter's algorithm, minus the hidden part: a window's contents are
 * fully opaque (window_draw copies the program's pixels and fills any
 * remainder) - all but a bare window's (window_hides) - so if the topmost window covering the clip rectangle
 * covers it COMPLETELY with its contents, nothing below it can show
 * through. Start there - no wallpaper or lower windows.
 * The common case it saves: a program animating in a window on top of
 * others repaints only its own pixels, not every layer beneath them.
 */
static void draw_scene(struct gfx_surface *s)
{
    struct gfx_rect clip = s->clip;
    int first = 0;
    bool covered = false;
    for (int i = stack_count - 1; i >= 0 && !covered; i--) {
        if (!snip_hides(stack[i]) && window_hides(stack[i], clip)) {
            first = i;
            covered = true;
        }
    }
    if (!covered) {
        gfx_blit(s, clip.x, clip.y, &desktop.wallpaper, clip);
        icons_draw(s);                  /* ~/Desktop, on the wallpaper */
    }
    for (int i = first; i < stack_count; i++)
        if (!snip_hides(stack[i]))      /* Snip keeps out of its own snips */
            window_draw(s, stack[i]);
    draw_snap_preview(s);
    bar_draw(s);
    notify_draw(s);
    micpill_draw(s);                    /* who records: over every window */
    if (popup.kind != POPUP_NONE && popup.draw != NULL)
        popup.draw(s);
    menu_layer_draw(s);                 /* over the pop-up that opened it */
    /* Brightness in software, where the kernel has no real backlight
     * (quick.c): the whole picture darkened - all but the pointer and the
     * statistics. */
    if (desktop.dim > 0)
        gfx_fill_rect(s, s->clip, gfx_rgba(0, 0, 0, desktop.dim));
    draw_overlay(s);
    dnd_draw(s);                        /* files being dragged */
    /* The pointer goes over the Magnifier's lens when a frame draws one
     * (magnify_frame_draw). */
    if (!magnify_drawing() && !snip_freezing())
        wm_cursor_draw(s, desktop.cursor, desktop.pointer_x, desktop.pointer_y);
}

/* The whole scene into `s` (its clip), as a frame draws it: for the shell
 * scene's pictures (shellscene.c). */
void compose_scene(struct gfx_surface *s)
{
    draw_scene(s);
}

/* The damage list in top-to-bottom order (then left to right): the
 * kernel copies the frame in one downward sweep (see TEARING above). */
static void sort_damage(struct gfx_damage *d)
{
    for (uint32_t i = 1; i < d->count; i++)
        for (uint32_t j = i; j > 0; j--) {
            struct gfx_rect *a = &d->rects[j - 1], *b = &d->rects[j];
            if (a->y < b->y || (a->y == b->y && a->x <= b->x))
                break;
            struct gfx_rect t = *a;
            *a = *b;
            *b = t;
        }
}

void compose_frame(void)
{
    uint64_t start = uptime_ns();
    if (!clock.started) {
        clock.started = true;
        clock.anchor = start;
    }
    uint64_t slot = slot_of(start);

    /* Missed slots: the frame was due in the slot the first change came
     * in (or the one after the last frame, if that slot had its frame
     * already), and is being made only now. */
    if (clock.pending_since != 0) {
        uint64_t expected = slot_of(clock.pending_since);
        if (clock.frames > 0 && expected <= clock.last_slot)
            expected = clock.last_slot + 1;
        if (slot > expected)
            clock.missed += slot - expected;
    }
    uint64_t late = clock.waiting_for != 0 && start > clock.waiting_for
                    ? start - clock.waiting_for : 0;
    clock.waiting_for = 0;
    clock.pending_since = 0;

    struct gfx_surface *s = &desktop.display.frame;
    struct gfx_damage *d = &desktop.display.damage;
    uint64_t pixels = 0, copy = 0, presented_at = start;
    bool capturing = snip_capturing();  /* Snip's capture screen instead */
    if (!capturing)
        magnify_frame_start(d);         /* damages what the lens needs */
    if (!gfx_damage_empty(d)) {
        sort_damage(d);
        for (uint32_t i = 0; i < d->count; i++) {
            gfx_set_clip(s, d->rects[i]);
            if (capturing)
                snip_draw(s);
            else
                draw_scene(s);
        }
        gfx_reset_clip(s);
        if (!capturing)
            magnify_frame_draw(s, d);   /* the lens, then the pointer */
        pixels = gfx_damage_area(d);
        uint64_t before = uptime_ns();
        if (gfx_display_present(&desktop.display) == -EPIPE)
            desktop.quit = true;        /* Ctrl+Alt+Backspace: the screen is gone */
        presented_at = uptime_ns();
        copy = presented_at - before;
    }

    clock.frames++;
    clock.last_slot = slot;
    clock.last_time = presented_at;
    clock.last_pixels = pixels;
    clock.pixels += pixels;
    unsigned at = clock.recent % RECENT;
    clock.compose_ns[at] = presented_at - start;
    clock.copy_ns[at] = copy;
    clock.late_ns[at] = late;
    clock.recent++;

    /* Now that it is on the screen, tell the programs whose frames were
     * presented that they may send the next one... */
    (void)send_acks();
    /* ...and answer the frame callbacks of the windows that can be seen.
     * The others keep theirs until they can. */
    /* The next slot after the moment it was shown - not after the slot it
     * was composed for: a frame that reached the screen late (a busy
     * machine) must not announce a "next" that has already passed. */
    uint64_t next = slot_start(slot_of(presented_at) + 1);
    for (int i = 0; i < stack_count; i++) {
        struct window *w = stack[i];
        if (!w->frame_wanted || !window_visible(w))
            continue;
        w->frame_wanted = false;
        if (w->client == NULL)
            continue;
        struct wm_ev_frame m = { { WM_EV_FRAME, w->id }, clock.frames, presented_at,
                                 clock.period_ns, next };
        client_send(w->client, &m, sizeof m, -1);
        clock.callbacks++;
    }
}
