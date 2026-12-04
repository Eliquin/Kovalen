/*
 * compose.c - building the picture on the screen, and the icons on the
 * desktop.
 *
 * Every change anywhere ends in damage(rect). Once per pass of the main
 * loop, compose() repaints each damaged rectangle COMPLETELY, from the
 * bottom up:
 *
 *     wallpaper -> desktop icons -> windows (bottom to top) ->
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

/* ------------------------------------------------------- desktop icons -- */

#define ICON_CELL_W   76
#define ICON_CELL_H   84
#define ICON_MARGIN   8

/* The catalog entries shown on the desktop. */
/* Files, Notepad, Calculator, Image Viewer, Pictures, About - indexes
 * into apps[] (apps.c), so keep the two in step when the catalog changes. */
static const int desktop_apps[] = { 0, 1, 2, 4, 6, 8 };
#define DESKTOP_ICON_COUNT ((int)(sizeof desktop_apps / sizeof desktop_apps[0]))

static int icon_selected = -1, icon_hover = -1;
static uint64_t icon_last_click;
static int icon_last_clicked = -1;

static struct gfx_rect icon_cell(int i)
{
    /* Down the left side, top to bottom, then the next column. */
    int32_t per_column = (desktop.work.h - ICON_MARGIN) / ICON_CELL_H;
    if (per_column < 1)
        per_column = 1;
    return gfx_rect_make(ICON_MARGIN + (i / per_column) * (ICON_CELL_W + 4),
                         desktop.work.y + ICON_MARGIN + (i % per_column) * ICON_CELL_H, ICON_CELL_W,
                         ICON_CELL_H - 6);
}

static int icon_at(int32_t x, int32_t y)
{
    for (int i = 0; i < DESKTOP_ICON_COUNT; i++)
        if (gfx_rect_contains(icon_cell(i), x, y))
            return i;
    return -1;
}

void desktop_icons_draw(struct gfx_surface *s)
{
    for (int i = 0; i < DESKTOP_ICON_COUNT; i++) {
        struct gfx_rect cell = icon_cell(i);
        if (gfx_rect_empty(gfx_rect_intersect(cell, s->clip)))
            continue;
        const struct app *a = &apps[desktop_apps[i]];
        if (i == icon_selected) {
            gfx_fill_round_rect(s, cell, 3, gfx_rgba(0x66, 0xB0, 0xFF, 0x60));
            gfx_draw_round_rect(s, cell, 3, 1, gfx_rgba(0xA8, 0xD8, 0xFF, 0xB0));
        } else if (i == icon_hover) {
            gfx_fill_round_rect(s, cell, 3, gfx_rgba(0x88, 0xC4, 0xFF, 0x30));
            gfx_draw_round_rect(s, cell, 3, 1, gfx_rgba(0xB8, 0xE0, 0xFF, 0x70));
        }
        const struct icon *icon = icon_get(a->icon);
        gfx_blend(s, cell.x + (cell.w - 48) / 2, cell.y + 4, &icon->large,
                  gfx_surface_rect(&icon->large), 255);
        /* The name, white with a dark shadow so it reads on any wallpaper. */
        struct gfx_rect label = gfx_rect_make(cell.x + 2, cell.y + 54, cell.w - 4, 30);
        struct gfx_rect shadow = label;
        shadow.x += 1;
        shadow.y += 1;
        gfx_draw_text_wrapped(s, desktop.font, shadow, a->name, GFX_ALIGN_CENTER,
                              gfx_rgba(0, 0, 0, 0xC0));
        gfx_draw_text_wrapped(s, desktop.font, label, a->name, GFX_ALIGN_CENTER, TEXT_LIGHT);
    }
}

static void set_icon_state(int *field, int value)
{
    if (*field == value)
        return;
    if (*field >= 0)
        damage(icon_cell(*field));
    *field = value;
    if (value >= 0)
        damage(icon_cell(value));
}

/* The pointer is over something else (a window, the taskbar). */
void desktop_icons_leave(void)
{
    set_icon_state(&icon_hover, -1);
}

/* The icon whose menu is open. */
static int menu_icon = -1;

/* What an icon's Properties show: the folder a shortcut opens (Pictures:
 * /res), else the program file. Desktop windows (About) have none. */
static bool icon_target(int i, char *out, size_t size)
{
    const struct app *a = &apps[desktop_apps[i]];
    if (a->internal != NULL || a->program == NULL)
        return false;
    if (a->argument != NULL && a->argument[0] == '/')
        strlcpy(out, a->argument, size);
    else
        snprintf(out, size, "/bin/%s", a->program);
    return true;
}

static void icon_menu_chosen(int index, void *context)
{
    (void)context;
    int i = menu_icon;
    if (i < 0 || i >= DESKTOP_ICON_COUNT)
        return;
    char target[FILE_PATH_MAX], command[FILE_PATH_MAX + 32];
    if (index == 0) {
        app_launch(desktop_apps[i], NULL);
    } else if (index == 2 && icon_target(i, target, sizeof target)) {
        /* The Properties window is part of Files: `files --properties`. */
        snprintf(command, sizeof command, "files --properties %s", target);
        int err = program_launch(command);
        if (err < 0) {
            char text[160];
            snprintf(text, sizeof text, "The Properties window couldn't be opened: %s.",
                     error_name(err));
            message_box("Properties", text, "info");
        }
    }
}

static void open_icon_menu(int i, int32_t x, int32_t y)
{
    char target[FILE_PATH_MAX];
    menu_icon = i;
    const struct menu_item items[] = {
        { "Open", false, true },
        { NULL, false, false },
        { "Properties", !icon_target(i, target, sizeof target), false },
    };
    menu_open(x, y, false, items, 3, icon_menu_chosen, NULL);
}

bool desktop_icons_pointer(const struct input_event *e)
{
    int hit = icon_at(e->x, e->y);
    set_icon_state(&icon_hover, hit);
    /* Right button: down selects the icon, up shows its menu. */
    if ((e->changed & BUTTON_RIGHT) && hit >= 0) {
        if (e->buttons & BUTTON_RIGHT)
            set_icon_state(&icon_selected, hit);
        else
            open_icon_menu(hit, e->x, e->y);
        return true;
    }
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    if (!left_down)
        return hit >= 0;
    set_icon_state(&icon_selected, hit);
    if (hit < 0)
        return false;
    if (hit == icon_last_clicked && desktop.now - icon_last_click < 450) {
        icon_last_clicked = -1;
        app_launch(desktop_apps[hit], NULL);
    } else {
        icon_last_clicked = hit;
        icon_last_click = desktop.now;
    }
    return true;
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
 * through. Start there - no wallpaper, desktop icons or lower windows.
 * The common case it saves: a program animating in a window on top of
 * others repaints only its own pixels, not every layer beneath them.
 */
static void draw_scene(struct gfx_surface *s)
{
    struct gfx_rect clip = s->clip;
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
        desktop_icons_draw(s);
    }
    for (int i = first; i < stack_count; i++)
        window_draw(s, stack[i]);
    draw_snap_preview(s);
    bar_draw(s);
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
