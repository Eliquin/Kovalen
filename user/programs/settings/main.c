/*
 * settings - Kovalen's Settings app (System Preferences).
 *
 *   settings              open it, on the page it was left on
 *   settings PAGE         open it on a page: appearance, wallpaper,
 *                         display, notifications, network, sound,
 *                         keyboard, mouse, users, lock, power, datetime,
 *                         storage, apps, about
 *   settings --selftest   check its calculations without a window; exit
 *                         code = number of failed checks (the kernel
 *                         tests run it)
 *   settings --uninstall-app NAME [--delete-data]
 *                         the Apps page's Uninstall without a window, as
 *                         root (the kernel tests; page_apps.c)
 *   settings --install-app FILE.kapp [--no-window] [--expect=NAME --sha256=HEX]
 *                         the install window of its own (Files' Install;
 *                         page_install.c); --no-window: the same as root,
 *                         without a window (the kernel tests, the root
 *                         dialog)
 *   settings --create-account NAME   (its password on standard input)
 *   settings --delete-account NAME [--delete-home]
 *                         the Users page's, as root, without a window:
 *                         what the root dialog runs (TK5c; page_users.c)
 *
 * THE WINDOW
 *   +-------------+--------------------------------------+
 *   | [ Search  ] |  Appearance                          |  <- page title
 *   |  Appearance |  +--------------------------------+  |
 *   |  Wallpaper  |  | card: rows and controls        |  |  <- the page
 *   |  Display    |  +--------------------------------+  |     (scrolls)
 *   |  ...        |                                      |
 *   +-------------+--------------------------------------+
 * The sidebar lists the categories (struct page, settingsapp.h). Typing
 * in the search field replaces them with RESULTS: each page whose name
 * matches, and each SETTING on a page that matches ("Mute" on Sound),
 * with the setting's name under the page's. Choosing a result opens the
 * page, scrolls to that setting and makes it flash (the anchors,
 * settingsapp.h).
 *
 * KEYBOARD
 *   Up / Down       the previous / next category or search result
 *   Tab, Shift+Tab  through the search field, the sidebar and every
 *                   control of the page; Enter or Space presses the
 *                   focused one; Left / Right move between choices
 *   Enter           in the sidebar: into the page (on a search result:
 *                   to the setting found)
 *   Ctrl+F          the search field; typing in the sidebar searches too
 *   Esc             close a box, clear the search, back to the sidebar
 *   Ctrl+Q, Alt+F4  quit (from the console also Esc)
 *
 * DRAWING
 * Two parts, the sidebar and the page panel, each redrawn only when
 * something in it changed (`dirty`), then presented together - nothing
 * is drawn while nothing changes. The page is drawn into the panel's
 * scrolling area with the panel's clip, so a page never needs to know
 * whether it is scrolled.
 *
 * THE EVENT LOOP never waits for anything but events: it sleeps in
 * wm_wait_event until the next event or the next thing it has to do -
 * a page's tick (once a second, for the clock), a page's background
 * work (settingsapp.h, NEVER BLOCKING), a spinner's next frame, the
 * toast going away, the hidden shell's answer.
 *
 * WHAT IT REMEMBERS (settings domain "settings", res/defaults/settings.conf)
 *   view.page        the page that was open
 *   window.width/height
 */
#include "settingsapp.h"

struct app_state app;

static const struct page *const pages[] = {
    &page_appearance, &page_wallpaper, &page_display, &page_accessibility,
    &page_notifications, &page_network, &page_wifi, &page_sound, &page_keyboard,
    &page_mouse, &page_users, &page_lock, &page_security, &page_agents, &page_power,
    &page_datetime, &page_region, &page_storage, &page_apps, &page_about,
};
#define PAGE_COUNT ((int)(sizeof pages / sizeof pages[0]))

#define SIDEBAR_W        220
#define SIDEBAR_W_NARROW 172
#define SEARCH_TOP       14
#define SEARCH_H         30
#define ITEMS_TOP        58
#define ITEM_H           32
#define ITEM_H_HINT      44     /* with the matching setting under the name */
#define GROUP_GAP        12
#define TITLE_H          60
#define COLUMN_MAX       680
#define SEARCH_MAX       40
#define RESULTS_MAX      24     /* search results in the sidebar           */
#define HITS_PER_PAGE    3      /* ...from any one page                     */
#define TOAST_MS         4500
#define FLASH_MS         1400   /* a setting found by the search glows      */
#define ANIMATE_MS       80     /* a spinner's frame                        */
#define WINDOW_W_DEFAULT 900
#define WINDOW_H_DEFAULT 620
#define MAX_CHILDREN     4      /* programs started from here (Disks)       */

#define DIRTY_SIDEBAR (1u << 0)
#define DIRTY_CONTENT (1u << 1)
#define DIRTY_ALL     (DIRTY_SIDEBAR | DIRTY_CONTENT)

enum area { AREA_SIDEBAR, AREA_SEARCH, AREA_CONTENT };

/* One entry of the sidebar: a page (no search), or a search result. */
struct item {
    int  page;
    char hint[SEARCH_TEXT_MAX];         /* "" = none                        */
    char anchor[SEARCH_TEXT_MAX];       /* where to jump; "" = the top       */
};

static struct {
    int       page;                 /* index into pages[]                   */
    enum area area;                 /* where the keyboard is                */
    char      search[SEARCH_MAX];
    struct item items[RESULTS_MAX]; /* the sidebar's entries                */
    int       item_count;
    int       selected;             /* the item that is lit (-1)            */
    int       hover_item;           /* -1                                   */
    bool      hover_search;
    int32_t   scroll;               /* the page's scroll offset             */
    int32_t   side_scroll;          /* the sidebar's: 20 pages don't fit a
                                       620-point window                     */
    int32_t   page_height;          /* what the page drew last time         */
    char      jump[SEARCH_TEXT_MAX];/* scroll to this anchor at next draw   */
    bool      jump_focus;           /* ...and focus its first control        */
    char      flash[SEARCH_TEXT_MAX];
    uint64_t  flash_until;
    char      toast[160];
    bool      toast_error;
    uint64_t  toast_until;
    unsigned  dirty;
    bool      animate;              /* draw again at next_frame             */
    uint64_t  next_frame;
    bool      work_now;             /* call every page's work() now         */
    uint64_t  next_work[PAGE_COUNT];
    int64_t   children[MAX_CHILDREN];
    int       child_count;
    bool      visible;
    bool      quit;
} ui = { .dirty = DIRTY_ALL, .hover_item = -1, .selected = -1, .visible = true };

/* ------------------------------------------------------------- layout -- */

struct layout {
    struct gfx_rect sidebar, search, panel, title, body;
    int32_t         column_x, column_w;
};

static void layout_compute(const struct gfx_surface *s, struct layout *l)
{
    int32_t w = s->width, h = s->height;
    int32_t side = w >= 640 ? SIDEBAR_W : SIDEBAR_W_NARROW;
    if (side > w)
        side = w;
    l->sidebar = gfx_rect_make(0, 0, side, h);
    l->search = gfx_rect_make(12, SEARCH_TOP, side - 24, SEARCH_H);
    l->panel = gfx_rect_make(side, 0, w - side, h);
    l->title = gfx_rect_make(side, 0, w - side, TITLE_H);
    l->body = gfx_rect_make(side, TITLE_H, w - side, h - TITLE_H > 0 ? h - TITLE_H : 0);
    int32_t margin = l->panel.w >= 520 ? 28 : 16;
    l->column_x = side + margin;
    l->column_w = l->panel.w - 2 * margin;
    if (l->column_w > COLUMN_MAX)
        l->column_w = COLUMN_MAX;
    if (l->column_w < 0)
        l->column_w = 0;
}

static struct gfx_rect item_rect(int index)
{
    int32_t y = ITEMS_TOP - ui.side_scroll;
    for (int i = 0; i < index; i++) {
        y += ui.items[i].hint[0] != '\0' ? ITEM_H_HINT : ITEM_H;
        if (pages[ui.items[i].page]->group_end && ui.search[0] == '\0')
            y += GROUP_GAP;
    }
    int32_t h = ui.items[index].hint[0] != '\0' ? ITEM_H_HINT : ITEM_H;
    return gfx_rect_make(10, y, 0, h);  /* width filled in by the caller */
}

/* The sidebar's scroll kept inside its items; with `follow`, the lit
 * item scrolled into view too (the keyboard moved it). */
static void sidebar_scroll_fix(const struct layout *l, bool follow)
{
    int32_t view = l->sidebar.h - ITEMS_TOP;
    if (ui.item_count == 0 || view <= 0) {
        ui.side_scroll = 0;
        return;
    }
    struct gfx_rect last = item_rect(ui.item_count - 1);
    int32_t content = last.y + last.h + 8 + ui.side_scroll - ITEMS_TOP;
    if (follow && ui.selected >= 0 && ui.selected < ui.item_count) {
        struct gfx_rect r = item_rect(ui.selected);
        if (r.y < ITEMS_TOP)
            ui.side_scroll -= ITEMS_TOP - r.y;
        else if (r.y + r.h > l->sidebar.h)
            ui.side_scroll += r.y + r.h - l->sidebar.h;
    }
    int32_t max = content > view ? content - view : 0;
    ui.side_scroll = ui.side_scroll < 0 ? 0 : ui.side_scroll > max ? max : ui.side_scroll;
}

/* -------------------------------------------------------------- state -- */

void app_redraw(void)
{
    ui.dirty |= DIRTY_CONTENT;
}

void app_animate(void)
{
    if (!ui.animate) {
        ui.animate = true;
        ui.next_frame = uptime_ms() + ANIMATE_MS;
    }
}

void app_work_soon(void)
{
    ui.work_now = true;
}

void app_toast(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(ui.toast, sizeof ui.toast, format, args);
    va_end(args);
    ui.toast_error = error;
    ui.toast_until = uptime_ms() + TOAST_MS;
    ui.dirty |= DIRTY_CONTENT;
}

bool app_save_system(const struct system_prefs *p)
{
    if (app.system == NULL) {
        app_toast(true, "The setting could not be saved: the settings folder can't be read.");
        return false;
    }
    int err = system_prefs_write(app.system, p);
    if (err == 0)
        err = settings_save(app.system);
    if (err < 0) {
        /* what is on disk is what shows: read it back */
        settings_refresh(app.system);
        app_toast(true, "The setting could not be saved: %s.", error_name(err));
        return false;
    }
    return true;
}

void app_system_prefs(struct system_prefs *p)
{
    system_prefs_read(app.system, p);   /* NULL reads as the defaults */
}

bool app_save_desktop(void)
{
    int err = settings_save(app.desktop);
    if (err < 0) {
        app_toast(true, "The setting could not be saved: %s.", error_name(err));
        return false;
    }
    return true;
}

/* Programs we started end on their own; collect them when they do, so
 * they don't linger as "zombies" (finished, not yet waited for). */
static void reap_children(void)
{
    for (int i = 0; i < ui.child_count;) {
        int code;
        if (wait_child_no_hang(ui.children[i], &code) == -EAGAIN) {
            i++;
            continue;
        }
        ui.children[i] = ui.children[--ui.child_count];
    }
}

bool app_launch(const char *program)
{
    return app_launch_with(program, NULL);
}

bool app_launch_with(const char *program, const char *argument)
{
    if (wm_standalone()) {
        app_toast(true, "Without the desktop only one program can be on the screen.");
        return false;
    }
    reap_children();
    if (ui.child_count == MAX_CHILDREN) {
        app_toast(true, "Programs started from here are still open; close one first.");
        return false;
    }
    const char *argv[] = { program, argument };
    int64_t pid = spawn(program, argv, argument != NULL ? 2 : 1);
    if (pid < 0) {
        app_toast(true, "%s could not be started: %s.", program, error_name((int)pid));
        return false;
    }
    ui.children[ui.child_count++] = pid;
    return true;
}

static const struct page *current(void)
{
    return pages[ui.page];
}

static bool sheet_open(void)
{
    return current()->sheet_open != NULL && current()->sheet_open();
}

static void set_page(int page)
{
    if (page < 0 || page >= PAGE_COUNT)
        return;
    if (page != ui.page && sheet_open() && current()->close_sheet != NULL)
        current()->close_sheet();
    bool changed = page != ui.page;
    ui.page = page;
    if (changed) {
        ui.scroll = 0;
        controls.focus_id = -1;
        controls.hover_id = -1;
        controls.press_id = -1;
    }
    current()->enter();
    ui.work_now = true;                 /* enter() may have started work */
    ui.dirty = DIRTY_ALL;
}

void app_show_page(const char *key)
{
    for (int p = 0; p < PAGE_COUNT; p++) {
        if (strcmp(pages[p]->key, key) != 0)
            continue;
        for (int i = 0; i < ui.item_count; i++)
            if (ui.items[i].page == p && ui.items[i].anchor[0] == '\0')
                ui.selected = i;
        set_page(p);
        return;
    }
}

/* Open item i of the sidebar: its page, and (a search result) scroll to
 * its setting. `focus`: also put the keyboard on that setting. */
static void open_item(int i, bool focus)
{
    if (i < 0 || i >= ui.item_count)
        return;
    ui.selected = i;
    set_page(ui.items[i].page);
    strlcpy(ui.jump, ui.items[i].anchor, sizeof ui.jump);
    ui.jump_focus = focus;
    if (ui.jump[0] == '\0' && focus) {
        ui.scroll = 0;
    }
    ui.dirty = DIRTY_ALL;
}

/* The sidebar's entries: every page (no search), or the results. */
static void apply_search(void)
{
    ui.item_count = 0;
    for (int p = 0; p < PAGE_COUNT && ui.item_count < RESULTS_MAX; p++) {
        if (ui.search[0] == '\0') {
            struct item *it = &ui.items[ui.item_count++];
            it->page = p;
            it->hint[0] = it->anchor[0] = '\0';
        } else {
            struct search_hit hits[HITS_PER_PAGE];
            int n = search_page(pages[p]->name, pages[p]->keywords, ui.search, hits,
                                HITS_PER_PAGE);
            for (int h = 0; h < n && ui.item_count < RESULTS_MAX; h++) {
                struct item *it = &ui.items[ui.item_count++];
                it->page = p;
                strlcpy(it->hint, hits[h].hint, sizeof it->hint);
                strlcpy(it->anchor, hits[h].anchor, sizeof it->anchor);
            }
        }
    }
    /* Best matches first: what starts with the query, then a word that
     * does, then the rest - each group in page order (a stable sort). So
     * "speed" opens Pointer speed (its keyword "Speed") before Network's
     * "Link speed". */
    if (ui.search[0] != '\0') {
        int rank[RESULTS_MAX];
        for (int i = 0; i < ui.item_count; i++)
            rank[i] = search_rank(ui.items[i].hint[0] != '\0' ? ui.items[i].hint
                                                              : pages[ui.items[i].page]->name,
                                  ui.search);
        for (int i = 1; i < ui.item_count; i++) {
            struct item moving = ui.items[i];
            int r = rank[i], j = i;
            for (; j > 0 && rank[j - 1] > r; j--) {
                ui.items[j] = ui.items[j - 1];
                rank[j] = rank[j - 1];
            }
            ui.items[j] = moving;
            rank[j] = r;
        }
    }
    /* Searching: open the best result as one types (it is lit, and its
     * setting flashes). No search: the open page's entry is lit. */
    int keep = -1;
    for (int i = 0; i < ui.item_count && keep < 0; i++)
        if (ui.items[i].page == ui.page)
            keep = i;
    if (ui.search[0] != '\0' && ui.item_count > 0) {
        ui.selected = 0;
        set_page(ui.items[0].page);
        strlcpy(ui.jump, ui.items[0].anchor, sizeof ui.jump);
        ui.jump_focus = false;
    } else {
        ui.selected = keep;
    }
    ui.hover_item = -1;
    ui.dirty = DIRTY_ALL;
}

/* -------------------------------------------------------------- drawing -- */

static void draw_sidebar(struct gfx_surface *s, const struct layout *l)
{
    sidebar_scroll_fix(l, ui.area == AREA_SIDEBAR);
    gfx_fill_rect(s, l->sidebar, COLOR_SIDEBAR);
    gfx_draw_vline(s, l->sidebar.x + l->sidebar.w - 1, 0, l->sidebar.h,
                   gfx_rgba(0x00, 0x00, 0x00, 0x60));

    /* The search field, like the launcher's. */
    struct gfx_rect r = l->search;
    bool focused = ui.area == AREA_SEARCH;
    gfx_fill_round_rect(s, r, 8, COLOR_FIELD);
    gfx_draw_round_rect(s, r, 8, focused ? 2 : 1,
                        focused ? COLOR_ACCENT
                                : ui.hover_search ? gfx_rgba(0xA0, 0xA0, 0xA0, 0x80)
                                                  : COLOR_FIELD_BORDER);
    draw_magnifier(s, (float)r.x + 16.0f, (float)r.y + (float)r.h / 2.0f - 1.0f, COLOR_TEXT_3);
    struct gfx_rect text = gfx_rect_make(r.x + 30, r.y, r.w - 38, r.h);
    if (ui.search[0] == '\0') {
        gfx_draw_text_in(s, fonts.normal, text, "Search settings", GFX_ALIGN_LEFT,
                         COLOR_TEXT_3);
        if (focused)
            gfx_draw_vline(s, text.x, r.y + 8, r.h - 16, COLOR_TEXT);
    } else {
        gfx_draw_text_in(s, fonts.normal, text, ui.search, GFX_ALIGN_LEFT, COLOR_TEXT);
        int32_t caret = text.x + gfx_text_width(fonts.normal, ui.search);
        if (focused && caret < r.x + r.w - 6)
            gfx_draw_vline(s, caret + 1, r.y + 8, r.h - 16, COLOR_TEXT);
    }

    /* The categories, or the results. */
    gfx_set_clip(s, gfx_rect_make(0, ITEMS_TOP - 4, l->sidebar.w, l->sidebar.h - ITEMS_TOP + 4));
    for (int i = 0; i < ui.item_count; i++) {
        const struct item *it = &ui.items[i];
        struct gfx_rect item = item_rect(i);
        item.w = l->sidebar.w - 20;
        if (item.y > l->sidebar.h)
            break;
        if (item.y + item.h < ITEMS_TOP - 4)
            continue;                   /* scrolled away above */
        bool selected = i == ui.selected;
        unsigned flags = (selected ? LOOK_ON : 0) | (i == ui.hover_item ? LOOK_HOT : 0);
        if (selected && ui.area == AREA_CONTENT)
            gfx_fill_round_rect(s, item, 7, gfx_rgba(0x2D, 0x7D, 0xD2, 0xA8));  /* less lit */
        else
            look_nav_item(s, item, flags);
        if (selected && ui.area == AREA_SIDEBAR && controls.focus_visible)
            draw_focus_ring(s, item, 7);
        int32_t icon = 22;
        int32_t line_y = item.y + (ITEM_H - icon) / 2;
        draw_category_icon(s, item.x + 6, line_y, icon, pages[it->page]->icon);
        struct gfx_rect label = gfx_rect_make(item.x + 38, item.y, item.w - 44, ITEM_H);
        gfx_draw_text_in(s, fonts.normal, label, pages[it->page]->name, GFX_ALIGN_LEFT,
                         COLOR_TEXT);
        if (it->hint[0] != '\0')
            gfx_draw_text_fit(s, fonts.small, label.x, item.y + ITEM_H - 6, it->hint, label.w,
                              selected ? gfx_rgb(0xDD, 0xEA, 0xF8) : COLOR_TEXT_3);
    }
    if (ui.item_count == 0) {
        gfx_draw_text_wrapped(s, fonts.normal,
                              gfx_rect_make(18, ITEMS_TOP + 8, l->sidebar.w - 36, 80),
                              "No settings match your search.", GFX_ALIGN_LEFT, COLOR_TEXT_3);
    }
    gfx_reset_clip(s);
}

static void draw_toast(struct gfx_surface *s, const struct layout *l)
{
    if (ui.toast[0] == '\0')
        return;
    int32_t w = gfx_text_width(fonts.normal, ui.toast) + 44;
    if (w > l->panel.w - 32)
        w = l->panel.w - 32;
    struct gfx_rect r = gfx_rect_make(l->panel.x + (l->panel.w - w) / 2,
                                      l->panel.y + l->panel.h - 52, w, 34);
    gfx_draw_shadow(s, r, 17, 10, gfx_rgba(0, 0, 0, 0x80));
    gfx_fill_round_rect(s, r, 17, gfx_rgb(0x3A, 0x3A, 0x3A));
    gfx_draw_round_rect(s, r, 17, 1, gfx_rgba(0x70, 0x70, 0x70, 0xA0));
    gfx_fill_circle(s, (float)r.x + 18.0f, (float)r.y + 17.0f, 4.0f,
                    ui.toast_error ? COLOR_DANGER : COLOR_GOOD);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 30, r.y, r.w - 40, r.h), ui.toast,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
}

/* If the keyboard-focused control is scrolled out of view, scroll to it.
 * True if the scroll changed (draw again). */
static bool scroll_to_focus(const struct layout *l)
{
    if (!controls.focus_visible || controls.focus_id < 0 || sheet_open())
        return false;
    for (int i = 0; i < controls.count; i++) {
        const struct control *c = &controls.list[i];
        if (c->id != controls.focus_id || c->value != controls.focus_value)
            continue;
        int32_t top = l->body.y + 8, bottom = l->body.y + l->body.h - 8;
        if (c->full.y < top) {
            ui.scroll -= top - c->full.y;
            return true;
        }
        if (c->full.y + c->full.h > bottom && c->full.h < bottom - top) {
            ui.scroll += c->full.y + c->full.h - bottom;
            return true;
        }
        return false;
    }
    return false;
}

/* A search result's setting was just drawn: scroll it to the top (as
 * far as the page allows), focus its first control if asked, and let
 * it flash. True if the scroll changed. */
static bool do_jump(const struct layout *l)
{
    const struct anchor *a = anchor_find(ui.jump);
    ui.jump[0] = '\0';
    if (a == NULL)
        return false;
    strlcpy(ui.flash, a->name, sizeof ui.flash);
    ui.flash_until = uptime_ms() + FLASH_MS;
    if (ui.jump_focus) {
        for (int i = 0; i < controls.count; i++) {
            const struct control *c = &controls.list[i];
            if (c->enabled && gfx_rect_overlaps(c->full, a->rect)) {
                control_focus(c->id, c->value);
                controls.focus_visible = true;
                break;
            }
        }
    }
    int32_t delta = a->rect.y - (l->body.y + 8);
    ui.scroll += delta;
    return delta != 0;
}

static void draw_flash(struct gfx_surface *s)
{
    if (ui.flash[0] == '\0')
        return;
    const struct anchor *a = anchor_find(ui.flash);
    if (a == NULL)
        return;
    struct gfx_rect r = gfx_rect_inset(a->rect, -2);
    gfx_fill_round_rect(s, r, 8, gfx_rgba(0x2D, 0x7D, 0xD2, 0x30));
    gfx_draw_round_rect(s, r, 8, 2, COLOR_ACCENT);
}

static void draw_content(struct gfx_surface *s, const struct layout *l)
{
    for (int pass = 0; pass < 4; pass++) {
        gfx_reset_clip(s);
        gfx_fill_rect(s, l->panel, COLOR_CONTENT);
        gfx_draw_text_fit(s, fonts.title, l->column_x, 20, current()->name, l->column_w,
                          COLOR_TEXT);

        /* The page, scrolled, clipped to the body. */
        gfx_set_clip(s, l->body);
        controls.count = 0;
        controls.clip = l->body;
        anchors.count = 0;
        struct gfx_rect area = gfx_rect_make(l->column_x, l->body.y + 4 - ui.scroll,
                                             l->column_w, 0);
        ui.page_height = current()->draw(s, area) + 28;

        /* Keep the scroll inside what there is (the page may have
         * shrunk, or the window grown). */
        int32_t max = ui.page_height - l->body.h;
        if (max < 0)
            max = 0;
        bool again = false;
        if (ui.jump[0] != '\0' && !sheet_open())
            again = do_jump(l);
        else if (scroll_to_focus(l))
            again = true;
        int32_t clamped = ui.scroll < 0 ? 0 : ui.scroll > max ? max : ui.scroll;
        if (clamped != ui.scroll) {
            ui.scroll = clamped;
            again = true;
        }
        if (again && pass < 3)
            continue;
        break;
    }
    draw_flash(s);
    /* A thin scroll bar when the page is taller than the panel. */
    if (ui.page_height > l->body.h && l->body.h > 40) {
        int32_t track = l->body.h - 16;
        int32_t thumb = (int32_t)((int64_t)track * l->body.h / ui.page_height);
        if (thumb < 24)
            thumb = 24;
        int32_t y = l->body.y + 8 + (int32_t)((int64_t)(track - thumb) * ui.scroll /
                                                (ui.page_height - l->body.h));
        gfx_fill_round_rect(s, gfx_rect_make(l->panel.x + l->panel.w - 8, y, 4, thumb), 2,
                            gfx_rgba(0xFF, 0xFF, 0xFF, 0x40));
    }
    gfx_reset_clip(s);
    /* A thin line under the title once the page scrolls under it. */
    if (ui.scroll > 0)
        gfx_draw_hline(s, l->panel.x, l->body.y - 1, l->panel.w, gfx_rgba(0, 0, 0, 0x70));
    if (sheet_open()) {
        controls.count = 0;
        controls.clip = l->panel;
        current()->draw_sheet(s, l->panel);
    }
    draw_toast(s, l);

    /* The focused control may be gone (page changed, box closed). */
    bool found = false;
    for (int i = 0; i < controls.count; i++)
        if (control_focused(controls.list[i].id, controls.list[i].value))
            found = true;
    if (!found)
        controls.focus_id = -1;
}

static void flush(void)
{
    if (ui.dirty == 0 || !ui.visible || app.window == NULL)
        return;
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    gfx_reset_clip(s);
    struct gfx_rect rects[2];
    size_t count = 0;
    if (ui.dirty & DIRTY_SIDEBAR) {
        draw_sidebar(s, &l);
        rects[count++] = l.sidebar;
    }
    if (ui.dirty & DIRTY_CONTENT) {
        draw_content(s, &l);
        rects[count++] = l.panel;
    }
    int err = ui.dirty == DIRTY_ALL ? wm_window_present(app.window, NULL, 0)
                                    : wm_window_present(app.window, rects, count);
    ui.dirty = 0;
    if (err == -EPIPE)
        ui.quit = true;
}

/* ---------------------------------------------------------- the keyboard -- */

static void sidebar_step(int delta)
{
    if (ui.item_count == 0)
        return;
    int i = ui.selected;
    i = i < 0 ? 0 : i + delta;
    if (i < 0)
        i = 0;
    if (i >= ui.item_count)
        i = ui.item_count - 1;
    open_item(i, false);
}

static void set_area(enum area area)
{
    ui.area = area;
    if (area != AREA_CONTENT && !sheet_open())
        controls.focus_id = -1;
    ui.dirty = DIRTY_ALL;
}

/* Move the keyboard focus through the page's controls. False when it
 * runs off either end (the caller moves on to the sidebar). */
static bool focus_step(int delta)
{
    int start = -1;
    for (int i = 0; i < controls.count; i++)
        if (control_focused(controls.list[i].id, controls.list[i].value))
            start = i;
    for (int i = start + delta; i >= 0 && i < controls.count; i += delta) {
        const struct control *c = &controls.list[i];
        if (!c->enabled)
            continue;
        /* A group of choices is one stop for Tab (the selected one is
         * reached with the arrows), as with radio buttons everywhere. */
        if (c->kind == CONTROL_CHOICE && start >= 0 &&
            controls.list[start].kind == CONTROL_CHOICE && controls.list[start].id == c->id)
            continue;
        control_focus(c->id, c->value);
        return true;
    }
    if (start < 0 && delta < 0 && controls.count > 0) {
        for (int i = controls.count - 1; i >= 0; i--)
            if (controls.list[i].enabled) {
                control_focus(controls.list[i].id, controls.list[i].value);
                return true;
            }
    }
    return false;
}

static const struct control *focused_control(void)
{
    for (int i = 0; i < controls.count; i++)
        if (control_focused(controls.list[i].id, controls.list[i].value))
            return &controls.list[i];
    return NULL;
}

/* Left / Right on a choice: the neighbour in its group, chosen at once. */
static bool choice_step(int delta)
{
    const struct control *c = focused_control();
    if (c == NULL || c->kind != CONTROL_CHOICE)
        return false;
    int index = (int)(c - controls.list);
    for (int i = index + delta; i >= 0 && i < controls.count; i += delta) {
        const struct control *n = &controls.list[i];
        if (n->id != c->id || n->kind != CONTROL_CHOICE)
            break;
        if (!n->enabled)
            continue;
        control_focus(n->id, n->value);
        current()->activate(n->id, n->value);
        app_redraw();
        return true;
    }
    return true;                        /* at the end: nothing to do, but used */
}

/* Into the page from the sidebar or the search: on a search result, to
 * the setting it found; else to the page's first control. */
static void enter_page(void)
{
    controls.focus_visible = true;
    set_area(AREA_CONTENT);
    controls.focus_id = -1;
    if (ui.selected >= 0 && ui.selected < ui.item_count &&
        ui.items[ui.selected].anchor[0] != '\0') {
        open_item(ui.selected, true);
        return;
    }
    /* The page's controls are those of the last frame: focus the first. */
    if (!focus_step(1))
        set_area(AREA_SIDEBAR);
}

static bool search_key(const struct input_event *e)
{
    size_t length = strlen(ui.search);
    switch (e->key) {
    case KEY_BACKSPACE:
        if (length > 0) {
            ui.search[length - 1] = '\0';
            apply_search();
        }
        return true;
    case KEY_ESCAPE:
        if (length > 0) {
            ui.search[0] = '\0';
            apply_search();
        } else {
            set_area(AREA_SIDEBAR);
        }
        return true;
    case KEY_ENTER:
    case KEY_KP_ENTER:
        if (ui.item_count > 0)
            enter_page();
        return true;
    case KEY_DOWN:
        set_area(AREA_SIDEBAR);
        if (ui.selected < 0)
            sidebar_step(1);
        return true;
    default:
        break;
    }
    if (e->codepoint >= 0x20 && e->codepoint < 0x7F && !(e->modifiers & (MOD_CTRL | MOD_ALT))) {
        if (length + 1 < sizeof ui.search) {
            ui.search[length] = (char)e->codepoint;
            ui.search[length + 1] = '\0';
            apply_search();
        }
        return true;
    }
    return false;
}

static void tab(bool backwards)
{
    controls.focus_visible = true;
    if (sheet_open()) {                 /* a box keeps Tab to itself */
        if (!focus_step(backwards ? -1 : 1)) {
            controls.focus_id = -1;
            focus_step(backwards ? -1 : 1);
        }
        app_redraw();
        return;
    }
    switch (ui.area) {
    case AREA_SEARCH:
        if (backwards) {
            set_area(AREA_CONTENT);
            controls.focus_id = -1;
            if (!focus_step(-1))
                set_area(AREA_SIDEBAR);
        } else {
            set_area(AREA_SIDEBAR);
        }
        break;
    case AREA_SIDEBAR:
        if (backwards) {
            set_area(AREA_SEARCH);
        } else {
            set_area(AREA_CONTENT);
            controls.focus_id = -1;
            if (!focus_step(1))
                set_area(AREA_SEARCH);
        }
        break;
    case AREA_CONTENT:
        if (!focus_step(backwards ? -1 : 1))
            set_area(backwards ? AREA_SIDEBAR : AREA_SEARCH);
        break;
    }
    ui.dirty = DIRTY_ALL;
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0;
    bool alt = (e->modifiers & MOD_ALT) != 0;
    bool shift = (e->modifiers & MOD_SHIFT) != 0;

    if ((ctrl && e->key == KEY_Q) || (alt && e->key == KEY_F4)) {
        ui.quit = true;
        return;
    }
    if (e->key == KEY_TAB && !ctrl && !alt) {
        tab(shift);
        return;
    }
    if (sheet_open()) {
        if (current()->key_press != NULL && current()->key_press(e)) {
            app_redraw();
            return;
        }
        if (e->key == KEY_ESCAPE && current()->close_sheet != NULL) {
            current()->close_sheet();
            app_redraw();
        } else if (e->key == KEY_LEFT || e->key == KEY_RIGHT) {
            choice_step(e->key == KEY_LEFT ? -1 : 1);
        } else if (e->key == KEY_SPACE || e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
            const struct control *c = focused_control();
            if (c != NULL && c->enabled && c->kind != CONTROL_FIELD) {
                current()->activate(c->id, c->value);
                app_redraw();
            }
        }
        return;
    }
    if (ctrl && e->key == KEY_F) {
        set_area(AREA_SEARCH);
        return;
    }
    if (ui.area == AREA_SEARCH && search_key(e))
        return;

    if (ui.area == AREA_CONTENT) {
        if (current()->key_press != NULL && current()->key_press(e)) {
            app_redraw();
            return;
        }
        const struct control *c = focused_control();
        switch (e->key) {
        case KEY_ESCAPE:
            set_area(AREA_SIDEBAR);
            return;
        case KEY_LEFT:
        case KEY_RIGHT:
            if (choice_step(e->key == KEY_LEFT ? -1 : 1))
                return;
            break;
        case KEY_SPACE:
        case KEY_ENTER:
        case KEY_KP_ENTER:
            if (c != NULL && c->enabled && c->kind != CONTROL_FIELD) {
                current()->activate(c->id, c->value);
                app_redraw();
            }
            return;
        case KEY_UP:
        case KEY_DOWN:
            ui.scroll += e->key == KEY_UP ? -40 : 40;
            app_redraw();
            return;
        default:
            break;
        }
    }

    switch (e->key) {
    case KEY_UP:
        set_area(AREA_SIDEBAR);
        sidebar_step(-1);
        return;
    case KEY_DOWN:
        set_area(AREA_SIDEBAR);
        sidebar_step(1);
        return;
    case KEY_HOME:
        open_item(0, false);
        return;
    case KEY_END:
        open_item(ui.item_count - 1, false);
        return;
    case KEY_PAGE_UP:
    case KEY_PAGE_DOWN:
        ui.scroll += e->key == KEY_PAGE_UP ? -300 : 300;
        app_redraw();
        return;
    case KEY_RIGHT:
    case KEY_ENTER:
    case KEY_KP_ENTER:
        if (ui.area == AREA_SIDEBAR)
            enter_page();
        return;
    case KEY_ESCAPE:
        if (ui.search[0] != '\0') {
            ui.search[0] = '\0';
            apply_search();
        } else if (wm_standalone()) {
            ui.quit = true;             /* from the console, Esc leaves */
        }
        return;
    default:
        break;
    }
    /* Typing in the sidebar starts a search, as in macOS. */
    if (ui.area == AREA_SIDEBAR && !ctrl && !alt && e->codepoint > 0x20 &&
        e->codepoint < 0x7F) {
        set_area(AREA_SEARCH);
        search_key(e);
    }
}

/* ------------------------------------------------------------ the mouse -- */

static const struct control *control_at(int32_t x, int32_t y)
{
    for (int i = controls.count - 1; i >= 0; i--)
        if (gfx_rect_contains(controls.list[i].rect, x, y))
            return &controls.list[i];
    return NULL;
}

/* The slider being dragged, or the field being selected in (the pressed
 * control, if it is of that kind), found by id: the list is rebuilt on
 * every draw, so a pointer into it would not last. */
static const struct control *pressed_control(enum control_kind kind)
{
    if (controls.press_id < 0)
        return NULL;
    for (int i = 0; i < controls.count; i++) {
        const struct control *c = &controls.list[i];
        if (c->id == controls.press_id && c->value == controls.press_value &&
            c->kind == kind)
            return c;
    }
    return NULL;
}

/* Tell the page where its slider is being dragged to. */
static void slide(const struct control *c, int32_t x, bool done)
{
    if (current()->slide != NULL)
        current()->slide(c->id, look_slider_value_at(c->full, x), done);
    app_redraw();
}

static void on_pointer(const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool sheet = sheet_open();

    /* The sidebar. */
    int hover_item = -1;
    bool hover_search = false;
    if (!sheet && gfx_rect_contains(l.sidebar, e->x, e->y)) {
        hover_search = gfx_rect_contains(l.search, e->x, e->y);
        for (int i = 0; i < ui.item_count && e->y >= ITEMS_TOP - 4; i++) {
            struct gfx_rect r = item_rect(i);
            r.w = l.sidebar.w - 20;
            if (gfx_rect_contains(r, e->x, e->y))
                hover_item = i;
        }
    }
    if (hover_item != ui.hover_item || hover_search != ui.hover_search) {
        ui.hover_item = hover_item;
        ui.hover_search = hover_search;
        ui.dirty |= DIRTY_SIDEBAR;
    }

    /* A page that follows the pointer (Security's training area). */
    if (!sheet && current()->pointer != NULL && gfx_rect_contains(l.panel, e->x, e->y))
        current()->pointer(e->x, e->y);

    /* The page's controls. */
    const struct control *c = control_at(e->x, e->y);
    int hid = c != NULL && c->enabled ? c->id : -1;
    int hvalue = c != NULL ? c->value : 0;
    if (hid != controls.hover_id || hvalue != controls.hover_value) {
        controls.hover_id = hid;
        controls.hover_value = hvalue;
        app_redraw();
    }

    if (e->wheel != 0 && !sheet && gfx_rect_contains(l.sidebar, e->x, e->y)) {
        ui.side_scroll -= e->wheel * 48;
        sidebar_scroll_fix(&l, false);
        ui.dirty |= DIRTY_SIDEBAR;
    }
    if (e->wheel != 0 && !sheet && gfx_rect_contains(l.panel, e->x, e->y)) {
        ui.scroll -= e->wheel * 48;
        app_redraw();
    }

    if (pressed) {
        controls.focus_visible = false;
        if (hover_search) {
            set_area(AREA_SEARCH);
        } else if (hover_item >= 0) {
            set_area(AREA_SIDEBAR);
            open_item(hover_item, false);
        } else if (c != NULL && c->enabled) {
            controls.press_id = c->id;
            controls.press_value = c->value;
            if (ui.area != AREA_CONTENT)
                set_area(AREA_CONTENT);
            control_focus(c->id, c->value);     /* fields take the typing */
            if (c->kind == CONTROL_FIELD && c->field != NULL)
                look_edit_click(c->field, c->full, e->x, (e->modifiers & MOD_SHIFT) != 0);
            if (c->kind == CONTROL_SLIDER)
                slide(c, e->x, false);          /* a click jumps there */
            app_redraw();
        } else if (gfx_rect_contains(l.panel, e->x, e->y)) {
            if (ui.area != AREA_CONTENT)
                set_area(AREA_CONTENT);
            if (!sheet)
                controls.focus_id = -1;
            app_redraw();
        }
    }
    /* Dragging in a field selects. */
    const struct control *typing = pressed_control(CONTROL_FIELD);
    if (typing != NULL && typing->field != NULL && !pressed && (e->buttons & BUTTON_LEFT)) {
        look_edit_click(typing->field, typing->full, e->x, true);
        app_redraw();
    }
    /* Dragging a slider: it follows the pointer, wherever it goes. */
    const struct control *held = pressed_control(CONTROL_SLIDER);
    if (held != NULL && !pressed) {
        bool done = !(e->buttons & BUTTON_LEFT);    /* let go (or a lost release) */
        slide(held, e->x, done);
        if (done)
            controls.press_id = -1;
        return;
    }
    if (released && controls.press_id >= 0) {
        int id = controls.press_id, value = controls.press_value;
        controls.press_id = -1;
        /* A press counts only if it is released over the same control. */
        if (c != NULL && c->enabled && c->id == id && c->value == value &&
            c->kind != CONTROL_FIELD)
            current()->activate(id, value);
        app_redraw();
    }
}

/* ----------------------------------------------------------- settings -- */

static void load_own_settings(void)
{
    const char *key = settings_get_string(app.own, "view", "page", "appearance");
    ui.page = 0;
    for (int i = 0; i < PAGE_COUNT; i++)
        if (strcmp(key, pages[i]->key) == 0)
            ui.page = i;
}

static void save_own_settings(void)
{
    if (strcmp(settings_get_string(app.own, "view", "page", ""), current()->key) != 0)
        settings_set_string(app.own, "view", "page", current()->key);
    const struct gfx_surface *surface = wm_window_surface(app.window);
    if (surface != NULL && !wm_standalone()) {
        if (surface->width != settings_get_int(app.own, "window", "width", WINDOW_W_DEFAULT))
            settings_set_int(app.own, "window", "width", surface->width);
        if (surface->height != settings_get_int(app.own, "window", "height", WINDOW_H_DEFAULT))
            settings_set_int(app.own, "window", "height", surface->height);
    }
    if (settings_dirty(app.own))
        settings_save(app.own);
}

/* ------------------------------------------------------- the event loop -- */

/* Every page's background work that is due; returns the earliest time
 * any of them wants to run again. */
static uint64_t run_work(uint64_t now)
{
    bool all = ui.work_now;
    ui.work_now = false;
    uint64_t next = UINT64_MAX;
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (pages[i]->work == NULL)
            continue;
        if (all || now >= ui.next_work[i])
            ui.next_work[i] = pages[i]->work(now);
        if (ui.next_work[i] < next)
            next = ui.next_work[i];
    }
    return next;
}

static int event_loop(void)
{
    uint64_t next_tick = (uptime_ms() / 1000 + 1) * 1000;
    uint64_t next_refresh = uptime_ms() + 2000;
    uint64_t next_work = 0;
    ui.work_now = true;
    while (!ui.quit) {
        uint64_t now = uptime_ms();
        if (now >= next_tick) {
            /* Once a second, on the second: the page may have news (the
             * clock, counters); it says if it does. */
            if (current()->tick != NULL && current()->tick())
                app_redraw();
            reap_children();
            next_tick = (now / 1000 + 1) * 1000;
        }
        if (now >= next_refresh) {
            /* Someone else (the panel's menu, `config set`) may have
             * changed the desktop's settings: show what is true now. */
            bool changed = settings_refresh(app.desktop);
            changed |= settings_refresh(app.system);
            if (changed)
                app_redraw();
            next_refresh = now + 2000;
        }
        if (ui.work_now || now >= next_work)
            next_work = run_work(now);
        if (ui.toast[0] != '\0' && now >= ui.toast_until) {
            ui.toast[0] = '\0';
            app_redraw();
        }
        if (ui.flash[0] != '\0' && now >= ui.flash_until) {
            ui.flash[0] = '\0';
            app_redraw();
        }
        if (ui.animate && now >= ui.next_frame) {
            ui.animate = false;             /* the page asks again if it goes on */
            app_redraw();
        }
        if (shell_busy() && now >= shell_deadline())
            shell_poll();
        flush();
        if (ui.work_now)
            continue;                       /* something started work: at once */

        now = uptime_ms();
        uint64_t wake = next_tick < next_refresh ? next_tick : next_refresh;
        if (next_work < wake)
            wake = next_work;
        if (ui.toast[0] != '\0' && ui.toast_until < wake)
            wake = ui.toast_until;
        if (ui.flash[0] != '\0' && ui.flash_until < wake)
            wake = ui.flash_until;
        if (ui.animate && ui.next_frame < wake)
            wake = ui.next_frame;
        if (shell_busy() && shell_deadline() < wake)
            wake = shell_deadline();
        uint64_t timeout = wake > now ? wake - now : 0;
        struct wm_event e;
        int r;
        int shell = shell_handle();
        if (shell >= 0 && !wm_standalone()) {
            uint32_t ready = 0;
            r = wm_wait_event_or(&e, timeout, shell, &ready);
        } else {
            /* Standalone the terminal can't be waited on with the
             * events: look at it often instead. */
            r = wm_wait_event(&e, shell >= 0 && timeout > 100 ? 100 : timeout);
            if (shell >= 0)
                shell_poll();
        }
        if (r < 0)
            return r;
        if (r == 2) {
            shell_poll();
            continue;
        }
        if (r == 0)
            continue;
        switch (e.type) {
        case WM_EVENT_KEY:
            on_key(&e.input);
            break;
        case WM_EVENT_POINTER:
            on_pointer(&e.input);
            break;
        case WM_EVENT_RESIZE:
            ui.dirty = DIRTY_ALL;
            break;
        case WM_EVENT_VISIBLE:
            ui.visible = e.on;
            if (e.on)
                ui.dirty = DIRTY_ALL;
            break;
        case WM_EVENT_CLOSE:
            ui.quit = true;
            break;
        case WM_EVENT_FRAME:        /* never asks for frames */
        case WM_EVENT_WINDOW_LIST:  /* nor watches the windows */
        case WM_EVENT_TRAY_MENU:     /* no tray menus */
        case WM_EVENT_SUMMON:        /* only Search is summoned */
        case WM_EVENT_DRAG_ENTER:    /* takes no drops: not answering */
        case WM_EVENT_DRAG_OVER:     /* refuses them (protocol.h)     */
        case WM_EVENT_DRAG_LEAVE:
        case WM_EVENT_DROP:
        case WM_EVENT_CHOSEN:        /* root work's answer (rootwork.c) */
            root_work_answer(&e.choose);
            break;
        case WM_EVENT_SAVED:         /* we ask for no files (wm_choose) */
        case WM_EVENT_SETTINGS:      /* not on kui yet (K483) */
        case WM_EVENT_DRAG_DONE:     /* and starts no drags */
        case WM_EVENT_ATTENTION:     /* only for the secure screen */
            break;
        case WM_EVENT_TRAY:     /* no tray icons */
            break;
        case WM_EVENT_GONE:
            ui.quit = true;
            return -EPIPE;
        case WM_EVENT_FOCUS:
            break;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- main -- */

static void usage(void)
{
    printf("usage: settings [PAGE]       open Settings, on a page:\n"
           "                             ");
    for (int i = 0; i < PAGE_COUNT; i++)
        printf("%s%s", pages[i]->key, i + 1 < PAGE_COUNT ? ", " : "\n");
    printf("       settings --selftest   check its calculations\n");
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return selftest_run();
    if (argc >= 2 && strcmp(argv[1], "--uninstall-app") == 0)
        return apps_uninstall_cli(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "--install-app") == 0)
        return install_app_main(argc, argv);
    if (argc >= 2 && (strcmp(argv[1], "--create-account") == 0 ||
                      strcmp(argv[1], "--delete-account") == 0))
        return users_account_cli(argc, argv);
    int wanted = -1;
    if (argc == 2) {
        for (int i = 0; i < PAGE_COUNT; i++)
            if (strcmp(argv[1], pages[i]->key) == 0)
                wanted = i;
    }
    if (argc > 2 || (argc == 2 && wanted < 0)) {
        usage();
        return 2;
    }

    fonts_init();
    app.desktop = settings_open("desktop");     /* NULL: defaults, read-only */
    app.own = settings_open("settings");
    app.system = settings_open(SYSTEM_PREFS_DOMAIN);   /* NULL: defaults, read-only */
    load_own_settings();
    if (wanted >= 0)
        ui.page = wanted;

    int err = 0;
    int32_t width = (int32_t)settings_get_int_in(app.own, "window", "width", WINDOW_W_DEFAULT,
                                                 480, 4096);
    int32_t height = (int32_t)settings_get_int_in(app.own, "window", "height",
                                                  WINDOW_H_DEFAULT, 320, 4096);
    app.window = wm_window_open(APP_TITLE, width, height, WM_FLAG_RESIZABLE, "settings", &err);
    if (app.window == NULL && (width != WINDOW_W_DEFAULT || height != WINDOW_H_DEFAULT))
        app.window = wm_window_open(APP_TITLE, WINDOW_W_DEFAULT, WINDOW_H_DEFAULT,
                                    WM_FLAG_RESIZABLE, "settings", &err);
    if (app.window == NULL) {
        printf("settings: can't open a window: %s\n", error_name(err));
        settings_close(app.desktop);
        settings_close(app.own);
        settings_close(app.system);
        return 1;
    }
    wm_screen_size(&app.screen_w, &app.screen_h, &app.work_h);
    apply_search();
    current()->enter();

    int status = event_loop();
    if (status != -EPIPE)
        save_own_settings();
    settings_close(app.desktop);
    settings_close(app.own);
    settings_close(app.system);
    wm_window_close(app.window);
    if (status == -EPIPE && wm_standalone())
        printf("settings: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return 0;
}
