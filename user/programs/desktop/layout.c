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
 * go and maximize to. The window frames follow the layout too
 * (windows.c).
 */
#include "desktop.h"

static bool loaded;

static struct gfx_rect base_for(enum desktop_layout layout)
{
    if (layout == LAYOUT_CLASSIC)
        return gfx_rect_make(0, 0, desktop.width, desktop.height - TASKBAR_HEIGHT);
    return panel_work_area();
}

/* The work area is the bar's rest less the docked on-screen keyboard's
 * strip at its bottom (vkeys.c, WM_DOCK): maximized windows fit above. */
static struct gfx_rect work_for(enum desktop_layout layout)
{
    struct gfx_rect r = base_for(layout);
    r.h -= vkeys_dock_height();
    return r;
}

struct gfx_rect layout_base_work(void)
{
    return base_for(desktop.layout);
}

static void layout_apply(enum desktop_layout layout)
{
    popup_close();
    /* Each layout has its own window frames: the contents keep their
     * size and place, the frames change around them. */
    static struct gfx_rect contents[MAX_WINDOWS];
    for (int i = 0; i < stack_count; i++)
        contents[i] = window_content(stack[i]);
    desktop.layout = layout;
    desktop.work = work_for(layout);
    windows_refit(contents);
    bar_changed();
    damage_all();
}

void layout_work_changed(void)
{
    if (!loaded)
        return;
    struct gfx_rect w = work_for(desktop.layout);
    if (w.x != desktop.work.x || w.y != desktop.work.y || w.w != desktop.work.w ||
        w.h != desktop.work.h)
        layout_apply(desktop.layout);
}

void layout_refresh(void)
{
    if (!loaded) {
        desktop.work = work_for(desktop.layout);
        return;
    }
    layout_apply(desktop.layout);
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
        desk_save_soon();               /* saving.c: off the screen's path */
    }
    if (layout != desktop.layout)
        layout_apply(layout);
}

/* ------------------------------------------------------------ the menu -- */

enum { BM_TITLE, BM_PANTHEON, BM_CLASSIC, BM_SEPARATOR, BM_TASKMGR, BM_SHOW_DESKTOP,
       BM_SEPARATOR2, BM_LOCK, BM_PANEL_SETTINGS, BM_COUNT };

/* "Lock the panel" (Pantheon): flip [panel] locked, kept at once. */
static void panel_lock_flip(void)
{
    if (desktop.settings == NULL)
        return;
    bool locked = panel_shape_now()->locked;
    if (settings_set_bool(desktop.settings, "panel", "locked", !locked) < 0 ||
        settings_save(desktop.settings) < 0) {
        message_box("Panel", "The panel's lock couldn't be saved.", "error");
        return;
    }
    panel_settings_changed();
}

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
    case BM_LOCK:         panel_lock_flip(); break;
    case BM_PANEL_SETTINGS:
        if (program_launch("settings panel") < 0)
            message_box("Panel", "Settings couldn't be opened.", "info");
        break;
    default: break;
    }
}

void bar_menu_open(int32_t x, int32_t y, bool above)
{
    bool pantheon = desktop.layout == LAYOUT_PANTHEON;
    const struct menu_item items[BM_COUNT] = {
        [BM_TITLE]        = { .label = "Layout", .disabled = true, .bold = true },
        /* The one in use is ticked and bold. */
        [BM_PANTHEON]     = { .label = pantheon ? "Pantheon (panel at the top)  \xE2\x9C\x93"
                                       : "Pantheon (panel at the top)", .disabled = false, .bold = pantheon },
        [BM_CLASSIC]      = { .label = pantheon ? "Classic (taskbar at the bottom)"
                                       : "Classic (taskbar at the bottom)  \xE2\x9C\x93", .disabled = false, .bold = !pantheon },
        [BM_SEPARATOR]    = { .label = NULL, .disabled = false, .bold = false },
        [BM_TASKMGR]      = { .label = "Task Manager", .disabled = false, .bold = false },
        [BM_SHOW_DESKTOP] = { .label = "Show desktop", .disabled = false, .bold = false },
        /* The panel's own (Pantheon only): locked shows the tick. */
        [BM_SEPARATOR2]   = { .label = NULL, .disabled = false, .bold = false },
        [BM_LOCK]         = { .label = panel_shape_now()->locked ? "Lock the panel  \xE2\x9C\x93"
                                                        : "Lock the panel", .disabled = false, .bold = false },
        [BM_PANEL_SETTINGS] = { .label = "Panel settings...", .disabled = false, .bold = false },
    };
    menu_open(x, y, above, items, pantheon ? BM_COUNT : BM_SEPARATOR2, bar_menu_chosen, NULL);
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

/* Where the flyout of an icon on the bar goes: centred on the icon and
 * kept on the screen; under the panel, or above the taskbar. */
struct gfx_rect bar_flyout_rect(struct gfx_rect anchor, int32_t w, int32_t h)
{
    int32_t x = anchor.x + anchor.w / 2 - w / 2;
    if (desktop.layout != LAYOUT_CLASSIC)
        return panel_flyout(anchor, x, w, h);
    if (x + w > desktop.width - 4)
        x = desktop.width - 4 - w;
    if (x < 4)
        x = 4;
    int32_t y = desktop.work.y + 4;
    if (desktop.layout == LAYOUT_CLASSIC) {
        y = desktop.work.y + desktop.work.h - 4 - h;
        if (y < 4)
            y = 4;
    }
    return gfx_rect_make(x, y, w, h);
}

void bar_draw(struct gfx_surface *s)
{
    if (windows_bar_hidden())
        return;                         /* a full-screen window is on top */
    if (desktop.layout == LAYOUT_CLASSIC)
        taskbar_draw(s);
    else
        panel_draw(s);
}

bool bar_pointer(const struct input_event *e)
{
    if (windows_bar_hidden())
        return false;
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
