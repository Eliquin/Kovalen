/*
 * compose.c - building the picture on the screen, and the icons on the
 * desktop.
 *
 * Every change anywhere ends in damage(rect). Once per pass of the main
 * loop, compose() repaints each damaged rectangle COMPLETELY, from the
 * bottom up:
 *
 *     wallpaper -> windows (bottom to top) ->
 *     snap preview -> taskbar -> pop-up -> mouse pointer
 *
 * with the drawing clipped to that rectangle (every gfx function
 * respects the clip), then presents just those rectangles. The damage
 * list (gfx/damage.h) merges overlapping and nearby rectangles, so a
 * dragged window costs one or two repaints, not hundreds.
 *
 * Painting everything in order is what makes see-through glass easy:
 * when a frame is blended, whatever is behind it is already there.
 */
#include "desktop.h"

void damage(struct gfx_rect r)
{
    gfx_damage_add(&desktop.display.damage, r);
}

void damage_all(void)
{
    gfx_damage_all(&desktop.display.damage);
}

struct gfx_rect work_area(void)
{
    return desktop.work;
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

/* Does `outer` contain all of `inner`? */
static bool rect_covers(struct gfx_rect outer, struct gfx_rect inner)
{
    return inner.x >= outer.x && inner.y >= outer.y &&
           inner.x + inner.w <= outer.x + outer.w &&
           inner.y + inner.h <= outer.y + outer.h;
}

/*
 * Everything, bottom to top, within s's clip rectangle.
 *
 * Painter's algorithm, minus the hidden part: a window's contents are
 * fully opaque (window_draw copies the program's pixels and fills any
 * remainder), so if the topmost window covering the clip rectangle
 * covers it COMPLETELY with its contents, nothing below it can show
 * through. Start there - no wallpaper or lower windows.
 * The common case it saves: a program animating in a window on top of
 * others repaints only its own pixels, not every layer beneath them.
 */
static void draw_scene(struct gfx_surface *s)
{
    struct gfx_rect clip = s->clip;
    if (lock_active()) {
        lock_draw(s);
        if (desktop.dim > 0)
            gfx_fill_rect(s, s->clip, gfx_rgba(0, 0, 0, desktop.dim));
        wm_cursor_draw(s, desktop.cursor, desktop.pointer_x, desktop.pointer_y);
        return;
    }
    int first = 0;
    bool covered = false;
    for (int i = stack_count - 1; i >= 0 && !covered; i--) {
        if (!stack[i]->minimized && rect_covers(window_content(stack[i]), clip)) {
            first = i;
            covered = true;
        }
    }
    if (!covered) {
        gfx_blit(s, clip.x, clip.y, &desktop.wallpaper, clip);
    }
    for (int i = first; i < stack_count; i++)
        window_draw(s, stack[i]);
    draw_snap_preview(s);
    bar_draw(s);
    notify_draw(s);
    if (popup.kind != POPUP_NONE && popup.draw != NULL)
        popup.draw(s);
    /* Brightness, in software (there is no backlight driver): the whole
     * picture darkened - all but the pointer. */
    if (desktop.dim > 0)
        gfx_fill_rect(s, s->clip, gfx_rgba(0, 0, 0, desktop.dim));
    wm_cursor_draw(s, desktop.cursor, desktop.pointer_x, desktop.pointer_y);
}

void compose(void)
{
    struct gfx_surface *s = &desktop.display.frame;
    struct gfx_damage *d = &desktop.display.damage;
    if (!gfx_damage_empty(d)) {
        for (uint32_t i = 0; i < d->count; i++) {
            gfx_set_clip(s, d->rects[i]);
            draw_scene(s);
        }
        gfx_reset_clip(s);
        if (gfx_display_present(&desktop.display) == -EPIPE)
            desktop.quit = true;        /* Ctrl+Alt+Backspace: the screen is gone */
    }
    /* Now that it is on the screen, tell the programs whose frames were
     * presented that they may send the next one. */
    for (int i = 0; i < stack_count; i++) {
        struct window *w = stack[i];
        if (!w->ack_due || w->client == NULL)
            continue;
        w->ack_due = false;
        struct wm_ev_presented m = { { WM_EV_PRESENTED, w->id }, w->ack_serial, 0 };
        client_send(w->client, &m, sizeof m, -1);
    }
}
