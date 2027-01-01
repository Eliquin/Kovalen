/*
 * settings - Kovalen's Settings app, on Kovalen UI (kui, TK7).
 *
 *   settings              open it, on the page it was left on
 *   settings PAGE         open it on a page, by its key ("network/wifi")
 *                         or an older name ("wifi"): categories.c
 *   settings --selftest [--golden-out DIR]
 *                         check its calculations and its pictures
 *                         without a window; exit code = failed checks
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
 *                         the Accounts page's, as root, without a window:
 *                         what the root dialog runs (TK5c; page_users.c)
 *
 * THE WINDOW
 *   +---------------+------------------------------------+
 *   | [ Search    ] |  Network > Wi-Fi                   |  <- the page's
 *   | v Network     |  +------------------------------+  |     title (a
 *   |     Wi-Fi     |  | card: rows and controls      |  |     sub-page's
 *   |     Ethernet  |  +------------------------------+  |     parent can
 *   | > Devices     |                                    |     be clicked)
 *   |   Display     |  (the page scrolls)                |
 *   +---------------+------------------------------------+
 * The sidebar is a kui list: it scrolls with its own scroll bar however
 * small the window is (the owner resizes it often), the keys move
 * through it, and a category with sub-pages folds open under it (the
 * tree is categories.c's one table). Typing in the search field turns
 * the list into RESULTS: each page whose name matches, and each SETTING
 * on a page that matches ("Mute" on Sound), with the setting's name
 * under the page's. Choosing a result opens the page, scrolls to that
 * setting and lights it for a moment (parts.c's anchors).
 *
 * KEYBOARD (most of it kui's own)
 *   Up / Down       in the sidebar: the previous / next page (opened at
 *                   once); Right / Left open and fold a category
 *   Tab, Shift+Tab  through the search field, the sidebar and every
 *                   control of the page
 *   Enter           in the search field: into the setting found
 *   Ctrl+F          the search field
 *   Esc             close a dialog, clear the search
 *   Ctrl+Q          quit
 *
 * TIME, NEVER BLOCKING. A timer once a second asks the shown page for
 * news (tick: the clock, counters) and every two seconds re-reads the
 * settings files someone else may have changed (the panel's menu,
 * `config set`). A page's background work (settingsapp.h) runs on a
 * one-shot timer set to the earliest moment any page asked for; the
 * hidden shell's terminal is watched (kui_watch) while a job runs.
 *
 * WHAT IT REMEMBERS (settings domain "settings", res/defaults/settings.conf)
 *   view.page        the key of the page that was open
 *   window.width/height
 */
#include "settingsapp.h"
#include "desk_icons.h"
#include "golden.h"

struct app_state app;

#define CAT_MAX          48      /* the pages (33 with Desktop icons, K1023) */
#define SIDEBAR_W        220             /* points */
#define SIDEBAR_W_NARROW 176
#define COLUMN_MAX       680
#define SEARCH_MAX       40
#define RESULTS_MAX      40             /* search results in the sidebar       */
#define HITS_PER_PAGE    3              /* ...from any one page                 */
#define TOAST_MS         4500
#define FLASH_MS         1400           /* a setting found by the search glows */
#define WINDOW_W_DEFAULT 900
#define WINDOW_H_DEFAULT 620
#define MAX_CHILDREN     4              /* programs started from here (Disks)  */
#define REFRESH_S        2              /* settings files re-read              */
#define WAIT_MAX_MS      (24u * 3600u * 1000u)

enum {
    MSG_NAV = 1, MSG_SEARCH, MSG_SECOND, MSG_WORK, MSG_TOAST_END, MSG_TOAST_CLOSE,
    MSG_FLASH_END, MSG_JUMP, MSG_SHELL, MSG_ROOT, MSG_CLOSE, MSG_FIND, MSG_QUIT, MSG_CRUMB,
    MSG_SHOWN, MSG_MINIMIZED,
    MSG_FOLD_0 = 100,                   /* + category                          */
};

/* One entry of the sidebar: a category (no search), or a search result. */
struct item {
    int  cat;
    char hint[SEARCH_TEXT_MAX];         /* "" = none                           */
    char anchor[SEARCH_TEXT_MAX];       /* where to jump; "" = the top         */
};

static struct {
    int      cat;                       /* the open category                   */
    int      msg_cat;                   /* whose messages are being made       */
    char     search[SEARCH_MAX];
    struct item items[RESULTS_MAX];     /* the sidebar's entries               */
    int      item_count;
    bool     open[CAT_MAX];             /* categories folded open              */
    char     flash[SEARCH_TEXT_MAX];    /* lit for a moment ("" none)          */
    int      flash_timer;
    char     jump[SEARCH_TEXT_MAX];     /* bring into view after the frame     */
    bool     jump_focus;                /* ...and give its control the keys    */
    char     toast[160];
    bool     toast_error;
    int      toast_timer;
    uint64_t next_work[CAT_MAX];
    bool     work_now;
    int      work_timer;
    uint64_t work_at;                   /* when work_timer fires (0 none)      */
    int      seconds;
    /* The once-a-second timer (page ticks, the settings files re-read):
     * stopped while the window is minimized, so an idle Settings that is
     * out of sight wakes nothing (audit 17, M4); started again, with a
     * tick at once, when the window is back in front. 0: stopped. */
    int      second_timer;
    int64_t  children[MAX_CHILDREN];
    int      child_count;
    bool     watching;                  /* the shell's terminal               */
    bool     headless;                  /* a self-test's scene                 */
    uint64_t now;                       /* headless: the scene's clock         */
    bool     root_task;                 /* K539: run as administrator by the
                                           root dialog: only its allow-list
                                           may be started (app_launch_with) */
} st;

static const struct page *current(void)
{
    return categories[st.cat].page;
}

static uint64_t now_ms(void)
{
    return st.headless ? st.now : uptime_ms();
}

uint32_t page_msg(int id, int choice)
{
    if (id < 1 || id > PAGE_ID_MAX || choice < 0 || choice > PAGE_CHOICE_MAX) {
        /* a page's own numbering is wrong: say so, and send nothing */
        printf("settings: page %s: control %d/%d out of range\n",
               categories[st.msg_cat].page->key, id, choice);
        return 0;
    }
    return PAGE_MSG_BASE | (uint32_t)st.msg_cat << 16 | (uint32_t)id << 8 | (uint32_t)choice;
}

bool app_headless(void)
{
    return st.headless;
}

/* The ids of the window's fixed parts: kui gives an element the id
 * kui_child_id(its parent's, its key), from the root down. */
static kui_id path_id(const char *const *keys, int count)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (int i = 0; i < count; i++)
        id = kui_child_id(id, kui_key(keys[i]));
    return id;
}

/* For the self-test: where the element at keys[0..count) of category
 * c's sidebar entry is (the tree, not a search), in the frame drawn
 * last. False if the entry or the element isn't shown. */
bool settings_sidebar_rect(struct kui_app *a, int c, const char *const *keys, int count,
                           struct gfx_rect *out)
{
    static const char *const nav[] = { "main", "side", "nav" };
    if (a == NULL || st.search[0] != '\0')
        return false;
    for (int i = 0; i < st.item_count; i++) {
        if (st.items[i].cat != c)
            continue;
        kui_id id = kui_child_id(path_id(nav, 3), kui_key_n("item", (uint64_t)c * 64 + (uint64_t)i));
        for (int k = 0; k < count; k++)
            id = kui_child_id(id, kui_key(keys[k]));
        return kui_rect_of(kui_app_ui(a), id, out);
    }
    return false;
}

static kui_id page_column_id(void)
{
    static const char *const keys[] = { "main", "panel", "scroll", "page" };
    return path_id(keys, 4);
}

static kui_id search_field_id(void)
{
    static const char *const keys[] = { "main", "side", "search" };
    return path_id(keys, 3);
}

/* --------------------------------------------------------- feedback -- */

void app_redraw(void)
{
    /* kui describes the view again after every message: nothing to do. */
}

void app_work_soon(void)
{
    st.work_now = true;
}

void app_toast(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(st.toast, sizeof st.toast, format, args);
    va_end(args);
    st.toast_error = error;
    if (app.kui != NULL) {
        if (st.toast_timer > 0)
            kui_timer_stop(app.kui, st.toast_timer);
        int t = kui_timer_start(app.kui, MSG_TOAST_END, TOAST_MS, false);
        st.toast_timer = t > 0 ? t : 0;
    }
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
        /* What is on disk is what shows: the change is dropped, not kept
         * pending for the next save to write without a word (audit 17,
         * M1; a refresh alone keeps pending changes on top). */
        (void)settings_discard(app.system);
        app_toast(true, "The setting could not be saved: %s.", error_name(err));
        return false;
    }
    return true;
}

/* The high-contrast reference scene (settings_scene): the page shows
 * the switch on, as the person who turned it on sees it. */
static bool scene_high_contrast;

void app_system_prefs(struct system_prefs *p)
{
    system_prefs_read(app.system, p);   /* NULL reads as the defaults */
    if (st.headless && scene_high_contrast)
        p->high_contrast = true;
}

bool app_save_desktop(void)
{
    int err = settings_save(app.desktop);
    if (err < 0) {
        (void)settings_discard(app.desktop);    /* as app_save_system */
        app_toast(true, "The setting could not be saved: %s.", error_name(err));
        return false;
    }
    return true;
}

bool app_refuse_agent(const struct kui_msg *m, const char *what)
{
    if (m == NULL || m->source != KUI_SOURCE_AGENT)
        return false;
    app_toast(true, "Only the person can change %s; an assistant may read it.", what);
    return true;
}

/* Programs we started end on their own; collect them when they do, so
 * they don't linger as "zombies" (finished, not yet waited for). */
static void reap_children(void)
{
    for (int i = 0; i < st.child_count;) {
        int code;
        if (wait_child_no_hang(st.children[i], &code) == -EAGAIN) {
            i++;
            continue;
        }
        st.children[i] = st.children[--st.child_count];
    }
}

bool app_launch(const char *program)
{
    return app_launch_with(program, NULL);
}

bool app_root_task(void)
{
    return st.root_task;
}

void app_test_root_task(bool on)
{
    st.root_task = on;
    st.toast[0] = '\0';                 /* nothing left for the pictures */
}

const char *app_toast_text(void)
{
    return st.toast;
}

bool app_launch_with(const char *program, const char *argument)
{
    /* Its name, for the toasts (the program is a full /bin path, so an
     * installed app of the same name never stands in for it). */
    const char *name = strncmp(program, "/bin/", 5) == 0 ? program + 5 : program;
    const char *argv[] = { name, argument };
    if (st.root_task && (strchr(name, '/') != NULL || login_root_program_rule(name) != NULL ||
                         login_root_arguments_rule(name, argument != NULL ? argv + 1 : NULL,
                                                   argument != NULL ? 1 : 0) != NULL)) {
        /* K539: run as administrator, only the root dialog's allow-list
         * may start (the kernel refuses the rest, and logs it). */
        app_toast(true, "Opening %s is " ROOT_TASK_NOT_HERE ".", name);
        return false;
    }
    if (st.headless) {
        app_toast(false, "%s would open now.", name);
        return false;
    }
    if (wm_standalone()) {
        app_toast(true, "Without the desktop only one program can be on the screen.");
        return false;
    }
    reap_children();
    if (st.child_count == MAX_CHILDREN) {
        app_toast(true, "Programs started from here are still open; close one first.");
        return false;
    }
    int64_t pid = spawn(program, argv, argument != NULL ? 2 : 1);
    if (pid < 0) {
        app_toast(true, "%s could not be started: %s.", name, error_name((int)pid));
        return false;
    }
    st.children[st.child_count++] = pid;
    return true;
}

int app_choose(int id, unsigned mode, const char *start, const char *types)
{
    if (app.kui == NULL || st.headless)
        return -ENOSYS;
    uint32_t msg = page_msg(id, 0);
    return msg == 0 ? -EINVAL : kui_choose(app.kui, msg, mode, start, NULL, types);
}

/* rootwork.c asks with the main window's message. */
int app_ask_root(unsigned action, const char *argument, bool option)
{
    if (app.kui == NULL || st.headless)
        return -ENOSYS;
    return kui_ask_root(app.kui, MSG_ROOT, action, argument, option);
}

/* ------------------------------------------------------------ pages -- */

/* Fold open the parents of category c (a sub-page shown is in sight). */
static void open_parents(int c)
{
    for (int p = categories[c].parent; p >= 0; p = categories[p].parent)
        st.open[p] = true;
    if (category_has_children(c))
        st.open[c] = true;
}

static void set_page(int c)
{
    if (c < 0 || c >= category_count)
        return;
    if (c != st.cat && current()->leave != NULL) {
        st.msg_cat = st.cat;
        current()->leave();
    }
    st.cat = c;
    st.msg_cat = c;
    open_parents(c);
    if (current()->enter != NULL)
        current()->enter();
    st.work_now = true;                 /* enter() may have started work */
}

/* The sidebar's entries: the tree as folded (no search), or the results;
 * `open_best`: searching opens the best result as one types. */
static void apply_search(bool open_best)
{
    st.item_count = 0;
    for (int c = 0; c < category_count && st.item_count < RESULTS_MAX; c++) {
        const struct page *pg = categories[c].page;
        if (st.search[0] == '\0') {
            int parent = categories[c].parent;
            if (parent >= 0 && !st.open[parent])
                continue;
            struct item *it = &st.items[st.item_count++];
            it->cat = c;
            it->hint[0] = it->anchor[0] = '\0';
            continue;
        }
        struct search_hit hits[HITS_PER_PAGE];
        int n = search_page(pg->name, pg->keywords, st.search, hits, HITS_PER_PAGE);
        for (int h = 0; h < n && st.item_count < RESULTS_MAX; h++) {
            struct item *it = &st.items[st.item_count++];
            it->cat = c;
            strlcpy(it->hint, hits[h].hint, sizeof it->hint);
            strlcpy(it->anchor, hits[h].anchor, sizeof it->anchor);
        }
    }
    if (st.search[0] == '\0')
        return;
    /* Best matches first: what starts with the query, then a word that
     * does, then the rest - each group in the tree's order (a stable
     * sort). So "speed" opens Pointer speed before Network's "Link speed". */
    int rank[RESULTS_MAX];
    for (int i = 0; i < st.item_count; i++)
        rank[i] = search_rank(st.items[i].hint[0] != '\0' ? st.items[i].hint
                                                          : categories[st.items[i].cat].page->name,
                              st.search);
    for (int i = 1; i < st.item_count; i++) {
        struct item moving = st.items[i];
        int r = rank[i], j = i;
        for (; j > 0 && rank[j - 1] > r; j--) {
            st.items[j] = st.items[j - 1];
            rank[j] = rank[j - 1];
        }
        st.items[j] = moving;
        rank[j] = r;
    }
    if (open_best && st.item_count > 0) {
        set_page(st.items[0].cat);
        strlcpy(st.jump, st.items[0].anchor, sizeof st.jump);
        st.jump_focus = false;
    }
}

void app_show_page(const char *key)
{
    int c = category_find(key);
    if (c < 0)
        return;
    set_page(c);
    st.jump[0] = '\0';
    if (st.search[0] == '\0')
        apply_search(false);
}

/* The sidebar's lit entry: the open page's (its result, when searching). */
static int chosen_item(void)
{
    for (int i = 0; i < st.item_count; i++)
        if (st.items[i].cat == st.cat)
            return i;
    return -1;
}

/* Open entry i: its page, and (a search result) its setting. */
static void open_item(int i, bool focus)
{
    if (i < 0 || i >= st.item_count)
        return;
    char anchor[SEARCH_TEXT_MAX];
    strlcpy(anchor, st.items[i].anchor, sizeof anchor);
    set_page(st.items[i].cat);
    strlcpy(st.jump, anchor, sizeof st.jump);
    st.jump_focus = focus;
    if (st.search[0] == '\0')
        apply_search(false);            /* a category folded open */
}

/* -------------------------------------------------------------- view -- */

/*
 * A SUB-PAGE IN THE TREE (the owner's choice, 29 December 2026: option
 * D's bar with option E's dots). An open category's sub-pages have no
 * icon: a thin bar in the accent colour runs down beside them, under the
 * parent's icon, from the first sub-page to the last, and a small dot
 * stands before each name - in the accent colour on the chosen one, dim
 * on the others, whose names are in the dimmer secondary text. The top
 * level keeps its chevron, its icon tile and its normal text, so a parent
 * and its children can't be mistaken for each other.
 *
 * Each item draws its own piece of the bar, the whole item high: the
 * list's items touch, so the pieces join into one bar. The first piece
 * starts BAR_INSET below the parent and the last ends BAR_INSET above the
 * next top-level row; those two are rounded.
 *
 * Colours are theme tokens, so light, dark and the accent follow. In high
 * contrast the chosen row is filled with the accent itself, so on that
 * row the bar's piece and the dot take the colour drawn on the accent
 * (on-accent) and stay visible; elsewhere the high-contrast accent and
 * text tokens are bright on black already.
 */
#define FOLD_W         18               /* the chevron's column (points): the
                                           same for a page without sub-pages,
                                           so every top-level icon lines up  */
#define ICON_W         20
#define BAR_W          3                /* points                            */
#define BAR_INSET      4                /* the bar's ends, from the rows'    */
#define LEVEL_PAD      18               /* kui's left pad for an item's .level
                                           1 (KUI_ITEM)                      */
/* After the sub-item's indent: the bar's middle under the parent's icon's
 * middle. The parent's icon starts at 2 (row pad) + FOLD_W + 8 (gap); a
 * sub-item's bar at LEVEL_PAD + 2 + BAR_LEFT. */
#define BAR_LEFT       (2 + FOLD_W + 8 + ICON_W / 2 - LEVEL_PAD - 2 - (BAR_W + 1) / 2)
#define DOT_SIZE       5
#define BAR_TO_DOT     14

static void sub_item_marks(kui_ui *ui, int cat, bool chosen)
{
    bool first = cat > 0 && categories[cat - 1].parent != categories[cat].parent;
    bool last = cat + 1 >= category_count || categories[cat + 1].parent != categories[cat].parent;
    bool on_accent = chosen && kui_high_contrast(ui);
    struct kui_color bar = KUI_TOKEN(on_accent ? KUI_C_ON_ACCENT : KUI_C_ACCENT);
    kui_box(ui, .key = kui_key("indent"), .width = KUI_FIXED(BAR_LEFT), .height = KUI_FIXED(1));
    kui_column(ui, KUI_KEY("bar"), .width = KUI_FIXED(BAR_W), .height = KUI_GROW) {
        if (first)
            kui_box(ui, .key = kui_key("top"), .height = KUI_FIXED(BAR_INSET),
                    .width = KUI_FIXED(BAR_W));
        kui_box(ui, .key = kui_key("piece"), .width = KUI_FIXED(BAR_W), .height = KUI_GROW,
                .background = bar, .radius = first || last ? 1 : 0);
        if (last)
            kui_box(ui, .key = kui_key("end"), .height = KUI_FIXED(BAR_INSET),
                    .width = KUI_FIXED(BAR_W));
    }
    kui_box(ui, .key = kui_key("gap"), .width = KUI_FIXED(BAR_TO_DOT - DOT_SIZE),
            .height = KUI_FIXED(1));
    kui_box(ui, .key = kui_key("dot"), .width = KUI_FIXED(DOT_SIZE),
            .height = KUI_FIXED(DOT_SIZE), .radius = 3,
            .background = KUI_TOKEN(on_accent ? KUI_C_ON_ACCENT
                                    : chosen  ? KUI_C_ACCENT
                                              : KUI_C_TEXT_3));
}

static void sidebar_item(kui_ui *ui, int i, bool chosen)
{
    const struct item *it = &st.items[i];
    const struct category *c = &categories[it->cat];
    bool tree = st.search[0] == '\0';
    bool child = tree && c->parent >= 0;
    if (child) {
        /* a sub-page in the tree: the bar and the dot, no icon (above) */
        kui_item(ui, .value = i, KUI_KEY_N("item", (uint64_t)it->cat * 64 + (uint64_t)i),
                 .checked = chosen, .level = 1, .name = c->page->name) {
            kui_row(ui, KUI_KEY("line"), .width = KUI_GROW, .height = KUI_GROW, .gap = 0,
                    .align_y = KUI_CENTER, .pad = { .left = 2, .right = 4 }) {
                sub_item_marks(ui, it->cat, chosen);
                kui_box(ui, .key = kui_key("space"), .width = KUI_FIXED(8),
                        .height = KUI_FIXED(1));
                /* the chosen one in the normal text colour (kui keeps it
                 * readable on the selection); the others dimmer */
                if (chosen)
                    kui_text(ui, c->page->name, .key = kui_key("label"), .width = KUI_GROW);
                else
                    kui_text(ui, c->page->name, .key = kui_key("label"), .width = KUI_GROW,
                             .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
        return;
    }
    /* a result's key: its category and which of its hits */
    kui_item(ui, .value = i, KUI_KEY_N("item", (uint64_t)it->cat * 64 + (uint64_t)i),
             .checked = chosen, .level = 0, .name = c->page->name) {
        kui_row(ui, KUI_KEY("line"), .width = KUI_GROW, .height = KUI_GROW, .gap = 8,
                .align_y = KUI_CENTER, .pad = { .left = 2, .right = 4 }) {
            /* the chevron in a column of its own width, and the same
             * column empty without sub-pages: every icon lines up (they
             * were 2 points apart before) */
            if (tree)
                kui_stack(ui, KUI_KEY("foldcol"), .width = KUI_FIXED(FOLD_W),
                          .height = KUI_FIXED(FOLD_W), .align_x = KUI_CENTER,
                          .align_y = KUI_CENTER) {
                    if (category_has_children(it->cat))
                        kui_disclosure(ui, .key = kui_key("fold"), .checked = st.open[it->cat],
                                       .msg = MSG_FOLD_0 + (uint32_t)it->cat,
                                       .name = c->page->name);
                }
            kui_stack(ui, KUI_KEY("icon"), .width = KUI_FIXED(ICON_W), .height = KUI_FIXED(ICON_W))
                part_icon(ui, c->page->icon, ICON_W);
            kui_column(ui, .width = KUI_GROW, .gap = 1) {
                kui_text(ui, c->page->name);
                if (it->hint[0] != '\0')
                    kui_text(ui, it->hint, .font = KUI_FONT(KUI_F_CAPTION),
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
        }
    }
}

static void view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    int32_t width = 0, height = 0;
    kui_frame_points(ui, &width, &height);
    int32_t side = width >= 640 ? SIDEBAR_W : SIDEBAR_W_NARROW;
    int32_t margin = width - side >= 520 ? 28 : 16;
    bool searching = st.search[0] != '\0';
    int chosen = chosen_item();
    const struct page *pg = current();
    int parent = categories[st.cat].parent;

    kui_row(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("side"), .width = KUI_FIXED(side), .height = KUI_GROW,
                   .background = KUI_TOKEN(KUI_C_SIDEBAR), .gap = 10,
                   .pad = { .left = 10, .right = 10, .top = 14, .bottom = 10 }) {
            kui_field(ui, st.search, KUI_KEY("search"), .variant = KUI_FIELD_SEARCH,
                      .placeholder = "Search settings", .msg = MSG_SEARCH,
                      .max_length = SEARCH_MAX - 1, .width = KUI_GROW,
                      .name = "Search settings");
            if (searching && st.item_count == 0) {
                kui_text(ui, "Nothing matches.", KUI_KEY("none"), .flags = KUI_WRAP,
                         .width = KUI_GROW, .color = KUI_TOKEN(KUI_C_TEXT_3),
                         .pad = { .left = 6, .top = 6 });
            } else {
                struct kui_range in;
                kui_list(ui, in, KUI_KEY("nav"), .width = KUI_GROW, .height = KUI_GROW,
                         .count = (uint32_t)st.item_count, .value = chosen, .msg = MSG_NAV,
                         .item_height = searching ? 44 : 34, .name = "Pages") {
                    for (uint32_t i = in.first; i < in.first + in.count; i++)
                        sidebar_item(ui, (int)i, (int)i == chosen);
                }
            }
        }
        kui_separator_v(ui);
        kui_column(ui, KUI_KEY("panel"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_row(ui, KUI_KEY("title"), .width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER,
                    .pad = { .left = margin, .right = margin, .top = 16, .bottom = 12 }) {
                if (parent >= 0) {
                    kui_link(ui, categories[parent].page->name, .key = kui_key("up"),
                             .msg = MSG_CRUMB, .font = KUI_FONT(KUI_F_TITLE));
                    kui_text(ui, "\xE2\x80\xBA", .key = kui_key("chevron"),
                             .font = KUI_FONT(KUI_F_TITLE), .color = KUI_TOKEN(KUI_C_TEXT_3));
                }
                kui_text(ui, pg->name, .key = kui_key("name"), .font = KUI_FONT(KUI_F_TITLE),
                         .width = KUI_GROW);
            }
            kui_scroll(ui, KUI_KEY("scroll"), .width = KUI_GROW, .height = KUI_GROW,
                       .pad = { .left = margin, .right = margin, .bottom = 24 }) {
                kui_column(ui, KUI_KEY("page"), .width = KUI_GROW, .max_width = COLUMN_MAX,
                           .gap = 8, .flags = pg->person_only ? KUI_PERSON_ONLY : 0) {
                    parts_begin(ui, page_column_id(), st.flash);
                    st.msg_cat = st.cat;
                    pg->view(ui);
                    parts_end();
                }
            }
            if (st.toast[0] != '\0')
                kui_infobar(ui, kui_key("toast"), st.toast_error ? KUI_C_DANGER : KUI_C_ACCENT,
                            st.toast, MSG_TOAST_CLOSE);
        }
    }
    kui_command(ui, .name = "Find a setting", .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'f'),
                .msg = MSG_FIND, .key = kui_key("cmd-find"));
    kui_command(ui, .name = "Quit", .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'q'),
                .msg = MSG_QUIT, .key = kui_key("cmd-quit"));
}

/* ------------------------------------------------------------ update -- */

/* Every page's background work that is due. */
static void run_work(uint64_t now)
{
    bool all = st.work_now;
    st.work_now = false;
    for (int i = 0; i < category_count; i++) {
        const struct page *pg = categories[i].page;
        if (pg->work != NULL && (all || now >= st.next_work[i])) {
            st.msg_cat = i;
            st.next_work[i] = pg->work(now);
        }
    }
    st.msg_cat = st.cat;
}

/* After each message: the work timer set to the earliest work (or the
 * shell's deadline), and the shell's terminal watched while a job runs. */
static void schedule(kui_app *a)
{
    uint64_t now = now_ms();
    uint64_t next = UINT64_MAX;
    if (st.work_now) {
        next = now;
    } else {
        for (int i = 0; i < category_count; i++)
            if (categories[i].page->work != NULL && st.next_work[i] < next)
                next = st.next_work[i];
    }
    if (shell_busy() && shell_deadline() < next)
        next = shell_deadline();
    if (next != st.work_at || st.work_timer <= 0) {
        if (st.work_timer > 0)
            kui_timer_stop(a, st.work_timer);
        st.work_timer = 0;
        st.work_at = 0;
        if (next != UINT64_MAX) {
            uint64_t wait = next > now ? next - now : 1;
            int t = kui_timer_start(a, MSG_WORK, wait > WAIT_MAX_MS ? WAIT_MAX_MS : (uint32_t)wait,
                                    false);
            if (t > 0) {
                st.work_timer = t;
                st.work_at = next;
            }
        }
    }
    int handle = shell_handle();
    if (shell_busy() && handle >= 0) {
        if (!st.watching && kui_watch(a, handle, MSG_SHELL) == 0)
            st.watching = true;
    } else {
        st.watching = false;
    }
}

static void save_own_settings(kui_app *a)
{
    if (app.own == NULL || st.headless)
        return;
    if (strcmp(settings_get_string(app.own, "view", "page", ""), current()->key) != 0)
        settings_set_string(app.own, "view", "page", current()->key);
    if (!wm_standalone()) {
        int32_t w = 0, h = 0;
        kui_frame_points(kui_app_ui(a), &w, &h);
        if (w >= 480 && w <= 4096 &&
            w != settings_get_int(app.own, "window", "width", WINDOW_W_DEFAULT))
            settings_set_int(app.own, "window", "width", w);
        if (h >= 320 && h <= 4096 &&
            h != settings_get_int(app.own, "window", "height", WINDOW_H_DEFAULT))
            settings_set_int(app.own, "window", "height", h);
    }
    if (settings_dirty(app.own))
        (void)settings_save(app.own);
}

static void page_message(const struct kui_msg *m)
{
    uint32_t c = (m->msg >> 16) & 0xFF, id = (m->msg >> 8) & 0xFF, choice = m->msg & 0xFF;
    if (c >= (uint32_t)category_count || id == 0)
        return;
    const struct page *pg = categories[c].page;
    if (pg->update == NULL)
        return;
    st.msg_cat = (int)c;
    pg->update((int)id, (int)choice, m);
    st.msg_cat = st.cat;
}

static void fold(int c, bool open)
{
    if (c < 0 || !category_has_children(c))
        return;
    st.open[c] = open;
    if (!open && categories[st.cat].parent == c)
        set_page(c);                    /* its shown sub-page folds away */
    apply_search(false);
}

static void jump_now(kui_app *a)
{
    /* The frame with the page is laid out: bring the setting found into
     * view, light it, and (Enter) give its control the keys. */
    if (st.jump[0] == '\0')
        return;
    kui_ui *ui = kui_app_ui(a);
    kui_id row = parts_anchor(st.jump);
    if (row != 0 && kui_reveal(ui, row) == 0) {
        strlcpy(st.flash, st.jump, sizeof st.flash);
        if (st.flash_timer > 0)
            kui_timer_stop(a, st.flash_timer);
        int t = kui_timer_start(a, MSG_FLASH_END, FLASH_MS, false);
        st.flash_timer = t > 0 ? t : 0;
        if (st.jump_focus)
            (void)kui_act(ui, parts_anchor_control(st.jump), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    }
    st.jump[0] = '\0';
}

/* Once a second while the window can be seen; `all`: the settings files
 * too, now (the window is back after being minimized). */
static void second(bool all)
{
    st.msg_cat = st.cat;
    if (current()->tick != NULL)
        (void)current()->tick();
    reap_children();
    if (++st.seconds % REFRESH_S == 0 || all) {
        /* Someone else (the panel's menu, `config set`) may have
         * changed the settings: show what is true now. */
        settings_refresh(app.desktop);
        settings_refresh(app.system);
    }
}

static void update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    app.kui = a;
    if (m->msg >= PAGE_MSG_BASE) {
        page_message(m);
    } else if (m->msg >= MSG_FOLD_0 && m->msg < MSG_FOLD_0 + (uint32_t)category_count) {
        fold((int)(m->msg - MSG_FOLD_0), m->value != 0);
    } else {
        switch (m->msg) {
        case MSG_NAV: {
            int i = (int)m->value;
            if (m->what == KUI_WHAT_EXPAND || m->what == KUI_WHAT_COLLAPSE) {
                if (i >= 0 && i < st.item_count && st.search[0] == '\0') {
                    int c = st.items[i].cat;
                    if (!category_has_children(c) && m->what == KUI_WHAT_COLLAPSE)
                        c = categories[c].parent;   /* Left on a sub-page: its parent */
                    fold(c, m->what == KUI_WHAT_EXPAND);
                }
            } else {
                open_item(i, m->what == KUI_WHAT_ACTIVATE);
            }
            break;
        }
        case MSG_SEARCH: {
            size_t n = m->text_len < sizeof st.search - 1 ? m->text_len : sizeof st.search - 1;
            if (n != strlen(st.search) || memcmp(st.search, m->text, n) != 0) {
                memcpy(st.search, m->text, n);
                st.search[n] = '\0';
                apply_search(true);
            }
            if (m->value == KUI_EDIT_SUBMIT && st.item_count > 0)
                open_item(chosen_item() >= 0 ? chosen_item() : 0, true);
            break;
        }
        case MSG_SECOND:
            second(false);
            break;
        case MSG_MINIMIZED:
            /* Out of sight: nothing to keep fresh (background work and the
             * hidden shell keep their own timers). */
            if (st.second_timer > 0) {
                kui_timer_stop(a, st.second_timer);
                st.second_timer = 0;
            }
            break;
        case MSG_SHOWN:
            if (m->value != 0 && st.second_timer == 0) {
                int t = kui_timer_start(a, MSG_SECOND, 1000, true);
                st.second_timer = t > 0 ? t : 0;
                second(true);       /* what changed while it was away */
            }
            break;
        case MSG_WORK:
            st.work_timer = 0;
            st.work_at = 0;
            run_work(now_ms());
            if (shell_busy() && now_ms() >= shell_deadline())
                shell_poll();
            break;
        case MSG_SHELL:
            st.watching = false;
            shell_poll();
            break;
        case MSG_ROOT:
            if (m->what == KUI_WHAT_CHOSEN)
                root_work_answer((uint32_t)m->last, (int)m->value);
            break;
        case MSG_TOAST_CLOSE:
            if (st.toast_timer > 0)
                kui_timer_stop(a, st.toast_timer);
            /* fall through */
        case MSG_TOAST_END:
            st.toast[0] = '\0';
            st.toast_timer = 0;
            break;
        case MSG_FLASH_END:
            st.flash[0] = '\0';
            st.flash_timer = 0;
            break;
        case MSG_JUMP:
            jump_now(a);
            break;
        case MSG_FIND:
            (void)kui_act(kui_app_ui(a), search_field_id(), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
            break;
        case MSG_CRUMB:
            if (categories[st.cat].parent >= 0) {
                set_page(categories[st.cat].parent);
                apply_search(false);
            }
            break;
        case MSG_QUIT:
        case MSG_CLOSE:
            save_own_settings(a);
            kui_quit(a, 0);
            break;
        default:
            break;
        }
    }
    /* A jump waits for the frame that lays the page out. */
    if (st.jump[0] != '\0' && m->msg != MSG_JUMP)
        (void)kui_timer_start(a, MSG_JUMP, 1, false);
    schedule(a);
}

static int setup(kui_app *a, void *user)
{
    (void)user;
    app.kui = a;
    int t = kui_timer_start(a, MSG_SECOND, 1000, true);
    if (t < 0)
        return -EAGAIN;
    st.second_timer = t;
    schedule(a);
    return 0;
}

static struct kui_app_def app_def(int32_t width, int32_t height)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = APP_TITLE, .icon = "settings",
        .width = width, .height = height, .resizable = true,
        .view = view, .update = update, .setup = setup, .close_msg = MSG_CLOSE,
        .shown_msg = MSG_SHOWN, .minimize_msg = MSG_MINIMIZED,
        .max_elements = 4096,
    };
}

/* -------------------------------------------------- reference scenes -- */

/* Headless: an app made for a self-test, its clock its own. */
int settings_headless_start(const char *page, int32_t w, int32_t h, kui_app **out)
{
    *out = NULL;
    fonts_init();
    st.headless = true;
    st.now = 1000;
    memset(st.open, 0, sizeof st.open);
    memset(st.next_work, 0, sizeof st.next_work);
    st.toast[0] = st.flash[0] = st.jump[0] = st.search[0] = '\0';
    st.toast_timer = st.flash_timer = st.work_timer = 0;
    st.work_at = 0;
    st.watching = false;
    int c = category_find(page);
    set_page(c >= 0 ? c : 0);
    apply_search(false);
    struct kui_app_def def = app_def(w, h);
    int r = kui_app_create(&def, out);
    if (r < 0)
        return r;
    app.kui = *out;
    return kui_app_frame(*out, w, h);
}

/* What the runner sends when the window is minimized (false) or back in
 * front (true), for a self-test; and whether the 1 s timer runs. */
void settings_headless_visible(kui_app *a, bool shown)
{
    struct kui_msg m = { .size = sizeof m, .msg = shown ? MSG_SHOWN : MSG_MINIMIZED,
                         .source = shown ? KUI_SOURCE_PROGRAM : KUI_SOURCE_PERSON,
                         .what = shown ? 0 : KUI_WHAT_MINIMIZE, .value = shown ? 1 : 0 };
    (void)kui_app_deliver(a, &m);
}

bool settings_headless_ticking(void)
{
    return st.second_timer > 0;
}

/* Let time pass (ms) and describe the frames that follow. */
int settings_headless_settle(kui_app *a, int32_t w, int32_t h, uint32_t ms)
{
    int r = 0;
    uint64_t end = st.now + (ms > 0 ? ms : 2);
    while (r == 0 && st.now < end) {
        st.now += 2;
        struct kui_event none = { .size = sizeof none, .time_ms = st.now };
        kui_app_event(a, &none);
        kui_app_tick(a, st.now);
        r = kui_app_frame(a, w, h);
    }
    return r;
}

void settings_headless_end(kui_app *a)
{
    kui_app_destroy(a);
    app.kui = NULL;
    st.second_timer = 0;                /* went with the app */
    st.search[0] = '\0';
    st.headless = false;
}

int settings_scene(int which, struct gfx_surface *out)
{
    static const struct { const char *page, *search; int32_t w, h; const char *anchor; }
        scenes[SETTINGS_SCENE_COUNT] = {
        [SETTINGS_SCENE_APPEARANCE]    = { "personalisation", "", 900, 620 },
        [SETTINGS_SCENE_ACCESSIBILITY] = { "accessibility", "", 900, 620 },
        [SETTINGS_SCENE_REGION]        = { "time/region", "", 900, 620 },
        [SETTINGS_SCENE_NOTIFICATIONS] = { "notifications", "", 900, 620 },
        [SETTINGS_SCENE_SHORT]         = { "personalisation", "", 760, 420 },
        [SETTINGS_SCENE_PANEL]         = { "personalisation/panel", "", 900, 1100 },
        [SETTINGS_SCENE_SEARCH]        = { "personalisation", "dark", 900, 620 },
        [SETTINGS_SCENE_ACCESSIBILITY_CONTRAST] = { "accessibility", "", 900, 620 },
        /* the sidebar's sub-pages (the bar and the dots) in high contrast
         * and in the light theme; Default apps */
        [SETTINGS_SCENE_PANEL_CONTRAST] = { "personalisation/panel", "", 900, 620 },
        [SETTINGS_SCENE_PANEL_LIGHT]    = { "personalisation/panel", "", 900, 620 },
        [SETTINGS_SCENE_DEFAULTS]       = { "apps/defaults", "", 900, 900 },
        /* K1023: Desktop icons - changed choices in the dark theme, the
         * usual ones in the light, Auto arrange in high contrast */
#define DESK_ICONS_SCENE { "personalisation/desktop-icons", "", 900, 1300 }
        [SETTINGS_SCENE_DESKTOP_ICONS]          = DESK_ICONS_SCENE,
        [SETTINGS_SCENE_DESKTOP_ICONS_LIGHT]    = DESK_ICONS_SCENE,
        [SETTINGS_SCENE_DESKTOP_ICONS_CONTRAST] = DESK_ICONS_SCENE,
#undef DESK_ICONS_SCENE
        /* (K1030-K1033) the panel page scrolled to its end, where the
         * launcher's section is (kui_reveal brings the last card, Start
         * again, into sight at the bottom), with settings that can be
         * saved (in memory) so its controls are live: Search hidden, the
         * icons 96 px apart */
        [SETTINGS_SCENE_LAUNCHER]          = { "personalisation/panel", "", 900, 900,
                                               "Usual arrangement" },
        [SETTINGS_SCENE_LAUNCHER_LIGHT]    = { "personalisation/panel", "", 900, 900,
                                               "Usual arrangement" },
        [SETTINGS_SCENE_LAUNCHER_CONTRAST] = { "personalisation/panel", "", 900, 900,
                                               "Usual arrangement" },
    };
    memset(out, 0, sizeof *out);
    if (which < 0 || which >= SETTINGS_SCENE_COUNT)
        return -EINVAL;
    int32_t w = scenes[which].w, h = scenes[which].h;
    if (gfx_surface_alloc(out, w, h) < 0)
        return -ENOMEM;
    kui_app *a = NULL;
    scene_high_contrast = which == SETTINGS_SCENE_ACCESSIBILITY_CONTRAST ||
                          which == SETTINGS_SCENE_PANEL_CONTRAST ||
                          which == SETTINGS_SCENE_DESKTOP_ICONS_CONTRAST ||
                          which == SETTINGS_SCENE_LAUNCHER_CONTRAST;
    bool light = which == SETTINGS_SCENE_PANEL_LIGHT ||
                 which == SETTINGS_SCENE_DESKTOP_ICONS_LIGHT ||
                 which == SETTINGS_SCENE_LAUNCHER_LIGHT;
    /* The desktop icons' pictures: a desktop.conf and a screen of their
     * own (1280 x 800, the panel at the top), whatever the machine's. */
    bool icons_scene = which >= SETTINGS_SCENE_DESKTOP_ICONS &&
                       which <= SETTINGS_SCENE_DESKTOP_ICONS_CONTRAST;
    struct settings *was_desktop = app.desktop;
    int32_t was_w = app.screen_w, was_h = app.screen_h;
    if (icons_scene) {
        (void)dir_create("/tmp/settings-scene-icons");
        app.desktop = settings_open_in("/tmp/settings-scene-icons", "desktop");
        if (app.desktop == NULL) {
            app.desktop = was_desktop;
            (void)dir_delete("/tmp/settings-scene-icons");
            gfx_surface_free(out);
            memset(out, 0, sizeof *out);
            return -ENOMEM;
        }
        settings_remove_all(app.desktop);
        struct desk_icon_prefs ip;
        desk_icon_prefs_default(&ip);
        if (which == SETTINGS_SCENE_DESKTOP_ICONS)
            desk_icon_prefs_read(&ip, "large", "top-right", 40, 30, 12, 8, "free", false);
        else if (which == SETTINGS_SCENE_DESKTOP_ICONS_CONTRAST)
            ip.arrange = DESK_ARRANGE_AUTO;
        if (which != SETTINGS_SCENE_DESKTOP_ICONS_LIGHT)
            (void)desk_icon_prefs_write(app.desktop, &ip);
        app.screen_w = 1280;
        app.screen_h = 800;
    }
    struct settings *saved_desktop = app.desktop;
    if (scenes[which].anchor != NULL) {
        /* desktop settings kept in memory only (the folder doesn't exist) */
        app.desktop = settings_open_in("/settings-scene-no-such-folder", "desktop");
        if (app.desktop == NULL) {
            app.desktop = saved_desktop;
            gfx_surface_free(out);
            memset(out, 0, sizeof *out);
            return -ENOMEM;
        }
        (void)settings_set_string(app.desktop, "launcher", "hidden_shortcuts", "search");
        (void)settings_set_int(app.desktop, "launcher", "column_spacing", 96);
    }
    int r = settings_headless_start(scenes[which].page, w, h, &a);
    if (r == 0 && (scene_high_contrast || light)) {
        /* what the runner does when the desktop says high contrast is on
         * (or the light theme) */
        struct kui_choices k = *kui_get_choices(kui_app_ui(a));
        k.high_contrast = scene_high_contrast;
        if (light)
            k.dark = false;
        int f = kui_app_follow(a, &k, light ? kui_system_theme(false) : NULL);
                                        /* the scale it now draws at, or -errno */
        r = f < 0 ? f : kui_app_frame(a, w, h);
    }
    if (r == 0 && scenes[which].search[0] != '\0') {
        (void)kui_act(kui_app_ui(a), search_field_id(), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        const char *q = scenes[which].search;
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = q,
                               .text_len = (uint32_t)strlen(q), .time_ms = st.now };
        kui_app_event(a, &e);
    }
    if (r == 0 && scenes[which].anchor != NULL) {
        kui_id row = parts_anchor(scenes[which].anchor);
        r = row != 0 ? kui_reveal(kui_app_ui(a), row) : -ENOENT;
        if (r == 0)
            r = kui_app_frame(a, w, h);
    }
    if (r == 0)
        r = settings_headless_settle(a, w, h, 6);
    if (r == 0)
        kui_paint(kui_app_ui(a), out, true);
    if (a != NULL)
        settings_headless_end(a);
    if (scenes[which].anchor != NULL) {
        settings_close(app.desktop);
        app.desktop = saved_desktop;
    }
    scene_high_contrast = false;
    if (icons_scene) {
        settings_close(app.desktop);    /* never saved: nothing to clean up */
        (void)dir_delete("/tmp/settings-scene-icons");
        app.desktop = was_desktop;
        app.screen_w = was_w;
        app.screen_h = was_h;
    }
    if (r < 0) {
        gfx_surface_free(out);
        memset(out, 0, sizeof *out);
    }
    return r < 0 ? r : 0;
}

/* -------------------------------------------------------------- main -- */

static void usage(void)
{
    printf("usage: settings [PAGE]       open Settings, on a page:\n");
    for (int i = 0; i < category_count; i++)
        printf("         %-24s %s\n", categories[i].page->key, categories[i].page->name);
    printf("       settings --selftest   check its calculations\n");
}

int main(int argc, char **argv)
{
    if (category_count > CAT_MAX) {
        printf("settings: %d categories, room for %d\n", category_count, CAT_MAX);
        return 1;
    }
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0)
        return selftest_run();
    if (argc == 4 && strcmp(argv[1], "--selftest") == 0 && strcmp(argv[2], "--golden-out") == 0) {
        golden_set_output(argv[3]);
        return selftest_run();
    }
    if (argc >= 2 && strcmp(argv[1], "--uninstall-app") == 0)
        return apps_uninstall_cli(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "--install-app") == 0)
        return install_app_main(argc, argv);
    if (argc >= 2 && (strcmp(argv[1], "--create-account") == 0 ||
                      strcmp(argv[1], "--delete-account") == 0))
        return users_account_cli(argc, argv);
    int wanted = argc == 2 ? category_find(argv[1]) : -1;
    if (argc > 2 || (argc == 2 && wanted < 0)) {
        usage();
        return 2;
    }

    st.root_task = process_is_root_task() != 0;
    fonts_init();
    app.desktop = settings_open("desktop");     /* NULL: defaults, read-only */
    app.own = settings_open("settings");
    app.system = settings_open(SYSTEM_PREFS_DOMAIN);   /* NULL: defaults, read-only */
    int saved = category_find(settings_get_string(app.own, "view", "page", ""));
    wm_screen_size(&app.screen_w, &app.screen_h, &app.work_h);
    set_page(wanted >= 0 ? wanted : saved >= 0 ? saved : category_find("personalisation"));
    apply_search(false);

    int32_t width = (int32_t)settings_get_int_in(app.own, "window", "width", WINDOW_W_DEFAULT,
                                                 480, 4096);
    int32_t height = (int32_t)settings_get_int_in(app.own, "window", "height",
                                                  WINDOW_H_DEFAULT, 320, 4096);
    struct kui_app_def def = app_def(width, height);
    int status = kui_run_app(&def);
    if (status < 0)
        printf("settings: can't open a window: %s\n", error_name(status));
    settings_close(app.desktop);
    settings_close(app.own);
    settings_close(app.system);
    parts_free();
    return status < 0 ? 1 : status;
}
