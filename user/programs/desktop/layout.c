/*
 * layout.c - the desktop's two looks, and switching between them.
 *
 *   Pantheon (the default)          Classic
 *   +-----------------------------+  +-----------------------------+
 *   | Apps [ooo 3 v]  Fri 4 Dec 15:42  root (|) |  |                             |
 *   +-----------------------------+  |                             |
 *   |                             |  |                             |
 *   |                             |  +-----------------------------+
 *   |                             |  | (o) [] [] []         15:42 ||
 *   +-----------------------------+  +-----------------------------+
 *
 * Pantheon follows ByteShell's Pantheon layout (itself after Linux Lite's
 * and elementary OS's panel): a thin panel along the top with the
 * Applications launcher, a drop-down of the open apps, the date and time
 * in the middle and the user's power menu on the right (panel.c,
 * launcher.c). Classic is the Windows 7 taskbar along the bottom with its
 * Start menu (taskbar.c, startmenu.c).
 *
 * The choice is the setting layout.style ("pantheon" or "classic") in
 * desktop.conf; right-clicking either bar offers the other, and
 * `config set desktop layout.style classic` works too (it shows within
 * two seconds). Everything else asks this file where the bar is: its
 * rectangle, and the WORK AREA - the rest of the screen, where windows
 * go and maximize to.
 */
#include "desktop.h"

static bool loaded;

static struct gfx_rect work_for(enum desktop_layout layout)
{
    if (layout == LAYOUT_CLASSIC)
        return gfx_rect_make(0, 0, desktop.width, desktop.height - TASKBAR_HEIGHT);
    return gfx_rect_make(0, PANEL_HEIGHT, desktop.width, desktop.height - PANEL_HEIGHT);
}

/* Windows move with the work area: maximized and snapped ones fill their
 * part of the new one, the others keep their title bar inside it. */
static void refit_windows(void)
{
    struct gfx_rect area = desktop.work;
    for (int i = 0; i < stack_count; i++) {
        struct window *w = stack[i];
        struct gfx_rect f = w->frame;
        if (w->maximized) {
            f = area;
        } else if (w->snapped) {
            f.y = area.y;
            f.h = area.h;
        } else {
            if (f.y < area.y)
                f.y = area.y;
            if (f.y > area.y + area.h - 24)
                f.y = area.y + area.h - 24;
        }
        /* Where it goes back to after maximize or snap, too. */
        if (w->restore.y < area.y)
            w->restore.y = area.y;
        if (f.x != w->frame.x || f.y != w->frame.y || f.w != w->frame.w || f.h != w->frame.h)
            window_set_frame(w, f);
    }
}

static void layout_apply(enum desktop_layout layout)
{
    popup_close();
    desktop.layout = layout;
    desktop.work = work_for(layout);
    refit_windows();
    bar_changed();
    damage_all();
}

void layout_load(void)
{
    const char *style = settings_get_string(desktop.settings, "layout", "style", "pantheon");
    enum desktop_layout layout = strcmp(style, "classic") == 0 ? LAYOUT_CLASSIC : LAYOUT_PANTHEON;
    if (!loaded || layout != desktop.layout) {
        loaded = true;
        layout_apply(layout);
    }
}

void layout_choose(enum desktop_layout layout)
{
    if (desktop.settings != NULL) {
        settings_set_string(desktop.settings, "layout", "style",
                            layout == LAYOUT_CLASSIC ? "classic" : "pantheon");
        settings_save(desktop.settings);
    }
    if (layout != desktop.layout)
        layout_apply(layout);
}

/* ------------------------------------------------------------ the menu -- */

enum { BM_TITLE, BM_PANTHEON, BM_CLASSIC, BM_SEPARATOR, BM_TASKMGR, BM_SHOW_DESKTOP, BM_COUNT };

static void bar_menu_chosen(int index, void *context)
{
    (void)context;
    switch (index) {
    case BM_PANTHEON: layout_choose(LAYOUT_PANTHEON); break;
    case BM_CLASSIC:  layout_choose(LAYOUT_CLASSIC); break;
    case BM_TASKMGR:
        for (int i = 0; i < app_count; i++)
            if (apps[i].program != NULL && strcmp(apps[i].program, "taskmgr") == 0)
                app_launch(i, NULL);
        break;
    case BM_SHOW_DESKTOP: windows_show_desktop(); break;
    default: break;
    }
}

void bar_menu_open(int32_t x, int32_t y, bool above)
{
    bool pantheon = desktop.layout == LAYOUT_PANTHEON;
    const struct menu_item items[BM_COUNT] = {
        [BM_TITLE]        = { "Layout", true, true },
        /* The one in use is ticked and bold. */
        [BM_PANTHEON]     = { pantheon ? "Pantheon (panel at the top)  \xE2\x9C\x93"
                                       : "Pantheon (panel at the top)", false, pantheon },
        [BM_CLASSIC]      = { pantheon ? "Classic (taskbar at the bottom)"
                                       : "Classic (taskbar at the bottom)  \xE2\x9C\x93", false,
                              !pantheon },
        [BM_SEPARATOR]    = { NULL, false, false },
        [BM_TASKMGR]      = { "Task Manager", false, false },
        [BM_SHOW_DESKTOP] = { "Show desktop", false, false },
    };
    menu_open(x, y, above, items, BM_COUNT, bar_menu_chosen, NULL);
}

/* ------------------------------------------------------- the dispatch -- */

struct gfx_rect bar_rect(void)
{
    return desktop.layout == LAYOUT_CLASSIC ? taskbar_rect() : panel_rect();
}

struct gfx_rect bar_clock_rect(void)
{
    return desktop.layout == LAYOUT_CLASSIC ? taskbar_clock_rect() : panel_clock_rect();
}

void bar_draw(struct gfx_surface *s)
{
    if (desktop.layout == LAYOUT_CLASSIC)
        taskbar_draw(s);
    else
        panel_draw(s);
}

bool bar_pointer(const struct input_event *e)
{
    return desktop.layout == LAYOUT_CLASSIC ? taskbar_pointer(e) : panel_pointer(e);
}

void bar_changed(void)
{
    if (desktop.layout == LAYOUT_CLASSIC) {
        taskbar_changed();
    } else {
        switcher_check();
        panel_changed();
    }
}

uint64_t bar_tick(void)
{
    return desktop.layout == LAYOUT_CLASSIC ? taskbar_tick() : panel_tick();
}

void bar_window_drawn(const struct window *w)
{
    if (desktop.layout == LAYOUT_CLASSIC)
        taskbar_window_drawn(w);
}

void main_menu_toggle(void)
{
    enum popup_kind mine = desktop.layout == LAYOUT_CLASSIC ? POPUP_START : POPUP_LAUNCHER;
    if (popup.kind != mine && popup.kind != POPUP_NONE)
        popup_close();
    if (mine == POPUP_START)
        start_menu_toggle();
    else
        launcher_toggle();
}
