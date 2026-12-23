/*
 * options.c - Search's Settings window (app.h): a second window of the
 * same program, opened by the gear in the status bar or the tray menu.
 *
 *   +-------------------------------------------------+
 *   |  Search settings                                |
 *   |  [General] [Folders] [Left out]                 |
 *   |  +-------------------------------------------+  |
 *   |  | Refresh the index                         |  |
 *   |  | (1 h) (6 h) (12 h) (24 h) (Never)         |  |
 *   |  | Indexed 2 hours ago        [ Index now ]  |  |
 *   |  +-------------------------------------------+  |
 *   |  | Removable drives                    (o-)  |  |
 *   |  | Hidden files and folders            (-o)  |  |
 *   |  | Minimize to the tray                (o-)  |  |
 *   |  | Start in the tray at login          (-o)  |  |
 *   |  | Ctrl+Space opens Search             (o-)  |  |
 *   |  +-------------------------------------------+  |
 *   +-------------------------------------------------+
 *
 * Folders and Left out are lists of full paths with a Remove button
 * each and a field to add one. Every change is saved at once (prefs.c);
 * a change to where the walk goes indexes again (hooks->changed(true)).
 */
#include "app.h"
#include "clipboard.h"

#define WIN_W     540
#define WIN_H     560
#define PAD       20
#define ROW       44            /* a switch's row                         */
#define LIST_ROW  32            /* a folder in a list                     */
#define FIELD_MAX SEARCH_PLACE_MAX
#define HITS_MAX  64

enum page { PAGE_GENERAL, PAGE_FOLDERS, PAGE_SKIP, PAGE_COUNT };
static const char *const page_names[PAGE_COUNT] = { "General", "Folders", "Left out" };

enum hit_kind {
    HIT_TAB, HIT_REFRESH, HIT_INDEX_NOW, HIT_SWITCH, HIT_REMOVE, HIT_ADD, HIT_FIELD,
};

enum toggle { SW_REMOVABLE, SW_HIDDEN, SW_TRAY, SW_START_TRAY, SW_CTRL_SPACE, SW_COUNT };
static const char *const toggle_names[SW_COUNT] = {
    "Removable drives (USB)", "Hidden files and folders", "Minimize to the tray",
    "Start in the tray at login", "Ctrl+Space opens Search",
};
static const char *const toggle_notes[SW_COUNT] = {
    "Index what is on them while they are plugged in",
    "Names starting with a dot, and those marked hidden",
    "The minimize button puts Search next to the clock",
    "Search waits in the tray, its index ready",
    "Anywhere on the desktop, even from the tray",
};

struct hit {
    struct gfx_rect r;
    enum hit_kind kind;
    int arg;
};

static struct {
    struct wm_window   *window;
    struct gfx_surface *s;
    int32_t w, h;
    bool    focused;
    struct search_prefs *p;
    struct settings *settings;
    struct options_hooks hooks;
    enum page page;
    bool    start_in_tray;          /* read when opened (startup.conf)    */
    char    field[FIELD_MAX];
    size_t  length, cursor, anchor;
    char    message[96];            /* "Not a folder" under the field     */
    struct hit hits[HITS_MAX];
    int     hit_count;
    int32_t px, py;
    int     pressed;                /* the hit pressed, -1 none           */
    bool    headless;               /* drawing a reference scene (o.s)    */
} o = { .pressed = -1 };

bool options_is_open(void)
{
    return o.window != NULL;
}

static void add_hit(struct gfx_rect r, enum hit_kind kind, int arg)
{
    if (o.hit_count < HITS_MAX)
        o.hits[o.hit_count++] = (struct hit){ r, kind, arg };
}

static unsigned hot(struct gfx_rect r)
{
    return gfx_rect_contains(r, o.px, o.py) ? LOOK_HOT : 0;
}

static bool toggle_value(int t)
{
    switch (t) {
    case SW_REMOVABLE:  return o.p->removable;
    case SW_HIDDEN:     return o.p->hidden;
    case SW_TRAY:       return o.p->tray;
    case SW_START_TRAY: return o.start_in_tray;
    default:            return o.p->ctrl_space;
    }
}

/* ------------------------------------------------------------ drawing -- */

static int32_t draw_general(struct gfx_surface *s, int32_t y)
{
    const struct gfx_font *normal = look_font(LOOK_FONT_NORMAL);
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL);
    int32_t cw = o.w - 2 * PAD;

    /* The refresh: five pills, then the status and Index now. */
    struct gfx_rect card = gfx_rect_make(PAD, y, cw, 128);
    look_card(s, card);
    gfx_draw_text(s, look_font(LOOK_FONT_BOLD), PAD + 16, y + 14, "Refresh the index",
                  LOOK_TEXT);
    int32_t x = PAD + 16;
    for (int i = 0; i < SEARCH_REFRESH_CHOICE_COUNT; i++) {
        char label[16];
        uint32_t h = search_refresh_choices[i];
        if (h == 0)
            strlcpy(label, "Never", sizeof label);
        else
            snprintf(label, sizeof label, "Every %u h", h);
        int32_t bw = look_button_width(label);
        struct gfx_rect b = gfx_rect_make(x, y + 40, bw, LOOK_BUTTON_H);
        bool on = o.p->refresh_hours == h;
        look_button(s, b, label, on ? LOOK_BUTTON_PRIMARY : LOOK_BUTTON_NORMAL, hot(b));
        add_hit(b, HIT_REFRESH, (int)h);
        x += bw + 8;
    }
    char status[128];
    status[0] = '\0';
    if (o.hooks.status != NULL)
        o.hooks.status(status, sizeof status);
    bool busy = o.hooks.indexing != NULL && o.hooks.indexing();
    const char *label = busy ? "Indexing..." : "Index now";
    int32_t bw = look_button_width(label);
    struct gfx_rect b = gfx_rect_make(PAD + cw - 16 - bw, y + 84, bw, LOOK_BUTTON_H);
    look_button(s, b, label, LOOK_BUTTON_NORMAL, busy ? LOOK_OFF : hot(b));
    if (!busy)
        add_hit(b, HIT_INDEX_NOW, 0);
    gfx_draw_text_in(s, small, gfx_rect_make(PAD + 16, y + 84, cw - 48 - bw, LOOK_BUTTON_H),
                     status, GFX_ALIGN_LEFT, LOOK_TEXT_2);
    y += 128 + 14;

    /* The switches. */
    card = gfx_rect_make(PAD, y, cw, SW_COUNT * ROW + 8);
    look_card(s, card);
    for (int t = 0; t < SW_COUNT; t++) {
        int32_t ry = y + 4 + t * ROW;
        struct gfx_rect row = gfx_rect_make(PAD, ry, cw, ROW);
        gfx_draw_text(s, normal, PAD + 16, ry + 5, toggle_names[t], LOOK_TEXT);
        gfx_draw_text(s, small, PAD + 16, ry + 24, toggle_notes[t], LOOK_TEXT_3);
        bool enabled = t != SW_TRAY || tray_available();
        struct gfx_rect sw = look_switch(s, PAD + cw - 16, ry + ROW / 2, toggle_value(t),
                                         enabled ? hot(row) : LOOK_OFF);
        (void)sw;
        if (enabled)
            add_hit(row, HIT_SWITCH, t);
        if (t + 1 < SW_COUNT)
            look_separator(s, PAD + 16, ry + ROW, cw - 32);
    }
    return y + SW_COUNT * ROW + 8;
}

static int32_t draw_list(struct gfx_surface *s, int32_t y, char list[][SEARCH_PLACE_MAX],
                         size_t count, size_t max, const char *title, const char *note,
                         const char *empty)
{
    const struct gfx_font *normal = look_font(LOOK_FONT_NORMAL);
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL);
    int32_t cw = o.w - 2 * PAD;
    size_t shown = count == 0 ? 1 : count;
    int32_t h = 56 + (int32_t)shown * LIST_ROW + 12 + LOOK_FIELD_H + 34;
    look_card(s, gfx_rect_make(PAD, y, cw, h));
    gfx_draw_text(s, look_font(LOOK_FONT_BOLD), PAD + 16, y + 12, title, LOOK_TEXT);
    gfx_draw_text_fit(s, small, PAD + 16, y + 32, note, cw - 32, LOOK_TEXT_3);
    int32_t ry = y + 56;
    if (count == 0)
        gfx_draw_text_in(s, normal, gfx_rect_make(PAD + 16, ry, cw - 32, LIST_ROW), empty,
                         GFX_ALIGN_LEFT, LOOK_TEXT_3);
    for (size_t i = 0; i < count; i++, ry += LIST_ROW) {
        int32_t bw = look_button_width("Remove");
        struct gfx_rect b = gfx_rect_make(PAD + cw - 16 - bw, ry + 2, bw, LIST_ROW - 4);
        gfx_draw_text_in(s, normal, gfx_rect_make(PAD + 16, ry, cw - 48 - bw, LIST_ROW),
                         list[i], GFX_ALIGN_LEFT, LOOK_TEXT);
        look_button(s, b, "Remove", LOOK_BUTTON_FLAT, hot(b));
        add_hit(b, HIT_REMOVE, (int)i);
        look_separator(s, PAD + 16, ry + LIST_ROW - 1, cw - 32);
    }
    if (count == 0)
        ry += LIST_ROW;
    ry += 12;
    int32_t bw = look_button_width("Add");
    struct gfx_rect field = gfx_rect_make(PAD + 16, ry, cw - 40 - bw, LOOK_FIELD_H);
    look_field(s, field, o.field, o.length, o.cursor, o.anchor, "/disk1/Photos",
               o.focused ? LOOK_FOCUS : 0);
    add_hit(field, HIT_FIELD, 0);
    struct gfx_rect b = gfx_rect_make(PAD + cw - 16 - bw, ry, bw, LOOK_BUTTON_H);
    bool can = o.length > 0 && count < max;
    look_button(s, b, "Add", LOOK_BUTTON_PRIMARY, can ? hot(b) : LOOK_OFF);
    if (can)
        add_hit(b, HIT_ADD, 0);
    if (o.message[0] != '\0')
        gfx_draw_text(s, small, PAD + 16, ry + LOOK_FIELD_H + 8, o.message, LOOK_WARNING);
    return y + h;
}

static void draw(void)
{
    if (o.window == NULL && !o.headless)
        return;
    struct gfx_surface *s = o.s;
    o.hit_count = 0;
    gfx_fill_rect(s, gfx_surface_rect(s), LOOK_WINDOW);
    gfx_draw_text(s, look_font(LOOK_FONT_TITLE), PAD, 16, "Search settings", LOOK_TEXT);
    int32_t x = PAD;
    for (int i = 0; i < PAGE_COUNT; i++) {
        int32_t tw = gfx_text_width(look_font(LOOK_FONT_NORMAL), page_names[i]) + 28;
        struct gfx_rect t = gfx_rect_make(x, 54, tw, 32);
        look_tab(s, t, page_names[i], (o.page == (enum page)i ? LOOK_ON : 0) | hot(t));
        add_hit(t, HIT_TAB, i);
        x += tw + 6;
    }
    int32_t y = 100;
    if (o.page == PAGE_GENERAL)
        draw_general(s, y);
    else if (o.page == PAGE_FOLDERS)
        draw_list(s, y, o.p->folders, o.p->folder_count, SEARCH_PLACES_MAX,
                  "Folders to index", "Search looks through these and everything in them.",
                  "None: the whole computer (/)");
    else
        draw_list(s, y, o.p->skip, o.p->skip_count, PREFS_SKIP_MAX, "Folders to leave out",
                  "Never indexed. Settings, other homes and the index itself never are.",
                  "Nothing besides the built-in places");
    if (o.window != NULL)
        wm_window_present(o.window, NULL, 0);
}

void options_refresh(void)
{
    if (o.window != NULL && o.page == PAGE_GENERAL)
        draw();
}

/* ------------------------------------------------------------ changes -- */

static void saved(bool index_changed)
{
    prefs_save(o.settings, o.p);
    if (o.hooks.changed != NULL)
        o.hooks.changed(index_changed);
}

static void toggle(int t)
{
    switch (t) {
    case SW_REMOVABLE:
        o.p->removable = !o.p->removable;
        saved(true);
        return;
    case SW_HIDDEN:
        o.p->hidden = !o.p->hidden;
        saved(true);
        return;
    case SW_TRAY:
        o.p->tray = !o.p->tray;
        break;
    case SW_START_TRAY:
        if (prefs_set_start_in_tray(!o.start_in_tray) == 0)
            o.start_in_tray = !o.start_in_tray;
        o.start_in_tray = prefs_start_in_tray();
        return;
    default:
        o.p->ctrl_space = !o.p->ctrl_space;
        break;
    }
    saved(false);
}

static void field_clear(void)
{
    o.length = o.cursor = o.anchor = 0;
    o.field[0] = '\0';
}

static void add_folder(void)
{
    o.field[o.length] = '\0';
    char path[FIELD_MAX];
    strlcpy(path, o.field, sizeof path);
    size_t n = strlen(path);
    while (n > 0 && path[n - 1] == ' ')
        path[--n] = '\0';
    struct file_info info;
    if (path[0] != '/') {
        snprintf(o.message, sizeof o.message, "A full path, starting with /");
        return;
    }
    if (file_stat(path, &info) < 0 || info.type != FILE_TYPE_DIR) {
        snprintf(o.message, sizeof o.message, "There is no folder %s", path);
        return;
    }
    bool ok = o.page == PAGE_FOLDERS
        ? prefs_list_add(o.p->folders, &o.p->folder_count, SEARCH_PLACES_MAX, path)
        : prefs_list_add(o.p->skip, &o.p->skip_count, PREFS_SKIP_MAX, path);
    if (!ok) {
        snprintf(o.message, sizeof o.message, "Already there, or the list is full");
        return;
    }
    /* "/" and other folders: the others are in "/" anyway. */
    o.message[0] = '\0';
    field_clear();
    saved(true);
}

static void remove_folder(size_t i)
{
    if (o.page == PAGE_FOLDERS) {
        prefs_list_remove(o.p->folders, &o.p->folder_count, i);
        if (o.p->folder_count == 0)
            prefs_list_add(o.p->folders, &o.p->folder_count, SEARCH_PLACES_MAX, "/");
    } else {
        prefs_list_remove(o.p->skip, &o.p->skip_count, i);
    }
    saved(true);
}

static void choose(const struct hit *h)
{
    switch (h->kind) {
    case HIT_TAB:
        if (o.page != (enum page)h->arg) {
            o.page = (enum page)h->arg;
            o.message[0] = '\0';
            field_clear();
        }
        break;
    case HIT_REFRESH:
        if (o.p->refresh_hours != (uint32_t)h->arg) {
            o.p->refresh_hours = (uint32_t)h->arg;
            saved(false);
        }
        break;
    case HIT_INDEX_NOW:
        if (o.hooks.index_now != NULL)
            o.hooks.index_now();
        break;
    case HIT_SWITCH:
        toggle(h->arg);
        break;
    case HIT_REMOVE:
        remove_folder((size_t)h->arg);
        break;
    case HIT_ADD:
        add_folder();
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------- input -- */

static void field_delete_selection(void)
{
    size_t a = o.cursor < o.anchor ? o.cursor : o.anchor;
    size_t b = o.cursor < o.anchor ? o.anchor : o.cursor;
    memmove(o.field + a, o.field + b, o.length - b);
    o.length -= b - a;
    o.cursor = o.anchor = a;
    o.field[o.length] = '\0';
}

static void field_insert(const char *bytes, size_t n)
{
    if (o.cursor != o.anchor)
        field_delete_selection();
    if (o.length + n >= FIELD_MAX)
        return;
    memmove(o.field + o.cursor + n, o.field + o.cursor, o.length - o.cursor);
    memcpy(o.field + o.cursor, bytes, n);
    o.length += n;
    o.cursor = o.anchor = o.cursor + n;
    o.field[o.length] = '\0';
    o.message[0] = '\0';
}

static size_t prev_char(size_t at)
{
    while (at > 0 && ((unsigned char)o.field[--at] & 0xC0) == 0x80)
        ;
    return at;
}

static size_t next_char(size_t at)
{
    if (at < o.length)
        at++;
    while (at < o.length && ((unsigned char)o.field[at] & 0xC0) == 0x80)
        at++;
    return at;
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0, shift = (e->modifiers & MOD_SHIFT) != 0;
    if (e->key == KEY_ESCAPE || ((e->modifiers & MOD_ALT) && e->key == KEY_F4)) {
        options_close();
        return;
    }
    if (e->key == KEY_TAB && ctrl) {
        o.page = (enum page)((o.page + (shift ? PAGE_COUNT - 1 : 1)) % PAGE_COUNT);
        field_clear();
        o.message[0] = '\0';
        return;
    }
    if (o.page == PAGE_GENERAL)
        return;                         /* no field there */
    switch (e->key) {
    case KEY_ENTER: case KEY_KP_ENTER:
        if (o.length > 0)
            add_folder();
        return;
    case KEY_LEFT:
        o.cursor = prev_char(o.cursor);
        if (!shift)
            o.anchor = o.cursor;
        return;
    case KEY_RIGHT:
        o.cursor = next_char(o.cursor);
        if (!shift)
            o.anchor = o.cursor;
        return;
    case KEY_HOME:
        o.cursor = 0;
        if (!shift)
            o.anchor = 0;
        return;
    case KEY_END:
        o.cursor = o.length;
        if (!shift)
            o.anchor = o.cursor;
        return;
    case KEY_BACKSPACE:
        if (o.cursor == o.anchor)
            o.anchor = prev_char(o.cursor);
        field_delete_selection();
        return;
    case KEY_DELETE:
        if (o.cursor == o.anchor)
            o.anchor = next_char(o.cursor);
        field_delete_selection();
        return;
    default:
        break;
    }
    if (ctrl) {
        if (e->key == KEY_A) {
            o.anchor = 0;
            o.cursor = o.length;
        } else if (e->key == KEY_V) {
            size_t n;
            int err;
            char *t = clipboard_get_text(&n, &err);
            if (t != NULL) {
                for (size_t i = 0; i < n; i++)
                    if (t[i] == '\n' || t[i] == '\r' || t[i] == '\t')
                        t[i] = ' ';
                field_insert(t, n);
                free(t);
            }
        }
        return;
    }
    char utf8[8];
    size_t n = 0;
    if (e->accent >= 0x20)
        n += gfx_utf8_encode(e->accent, utf8);
    if (e->codepoint >= 0x20 && e->codepoint != 0x7F)
        n += gfx_utf8_encode(e->codepoint, utf8 + n);
    if (n > 0)
        field_insert(utf8, n);
}

static void on_pointer(const struct input_event *e)
{
    o.px = e->x;
    o.py = e->y;
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    int under = -1;
    for (int i = 0; i < o.hit_count; i++)
        if (gfx_rect_contains(o.hits[i].r, e->x, e->y))
            under = i;
    wm_window_set_cursor(o.window, under >= 0 && o.hits[under].kind == HIT_FIELD
                                   ? WM_CURSOR_TEXT : WM_CURSOR_ARROW);
    if (left_down) {
        o.pressed = under;
        if (under >= 0 && o.hits[under].kind == HIT_FIELD) {
            o.cursor = look_field_offset(o.hits[under].r, o.field, o.length, o.cursor, e->x);
            if (!(e->modifiers & MOD_SHIFT))
                o.anchor = o.cursor;
            o.pressed = -1;
        }
    } else if (left_up) {
        if (o.pressed >= 0 && o.pressed == under) {
            struct hit h = o.hits[under];
            choose(&h);
        }
        o.pressed = -1;
    }
}

/* ------------------------------------------------------------ window -- */

void options_open(struct search_prefs *p, struct settings *s, const struct options_hooks *hooks)
{
    o.p = p;
    o.settings = s;
    o.hooks = *hooks;
    if (o.window != NULL) {
        wm_window_control(wm_window_id(o.window), WM_ACTION_ACTIVATE);
        draw();
        return;
    }
    int err = 0;
    o.window = wm_window_open("Search settings", WIN_W, WIN_H, 0, "settings", &err);
    if (o.window == NULL)
        return;                 /* standalone: one window only */
    o.s = wm_window_surface(o.window);
    o.w = o.s->width;
    o.h = o.s->height;
    o.focused = true;
    o.page = PAGE_GENERAL;
    o.pressed = -1;
    o.message[0] = '\0';
    o.start_in_tray = prefs_start_in_tray();
    field_clear();
    draw();
}

/* The window drawn headless on `page` (0 General, 1 Folders) into a new
 * surface `out` (its pixels the caller's to free): main.c's scenes. */
int options_scene(int page, struct search_prefs *p, const struct options_hooks *hooks,
                  struct gfx_surface *out)
{
    uint32_t *pixels = malloc((size_t)WIN_W * WIN_H * 4);
    if (pixels == NULL)
        return -ENOMEM;
    gfx_surface_init(out, pixels, WIN_W, WIN_H, WIN_W);
    o.window = NULL;
    o.s = out;
    o.w = WIN_W;
    o.h = WIN_H;
    o.focused = true;
    o.p = p;
    o.settings = NULL;
    o.hooks = *hooks;
    o.page = page == 1 ? PAGE_FOLDERS : PAGE_GENERAL;
    o.pressed = -1;
    o.message[0] = '\0';
    o.start_in_tray = false;
    o.px = o.py = -1;
    field_clear();
    o.headless = true;
    draw();
    o.headless = false;
    o.s = NULL;
    return 0;
}

void options_close(void)
{
    if (o.window == NULL)
        return;
    wm_window_close(o.window);
    o.window = NULL;
}

bool options_event(const struct wm_event *e)
{
    if (o.window == NULL || e->window != o.window)
        return false;
    switch (e->type) {
    case WM_EVENT_CLOSE:
        options_close();
        return true;
    case WM_EVENT_KEY:
        on_key(&e->input);
        break;
    case WM_EVENT_POINTER:
        on_pointer(&e->input);
        break;
    case WM_EVENT_RESIZE:
        o.s = wm_window_surface(o.window);
        o.w = o.s->width;
        o.h = o.s->height;
        break;
    case WM_EVENT_FOCUS:
        o.focused = e->on;
        break;
    default:
        break;
    }
    draw();
    return true;
}
