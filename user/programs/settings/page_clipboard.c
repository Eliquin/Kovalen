/*
 * page_clipboard.c - Clipboard: what is on it now, and its history (as
 * Windows' Settings > System > Clipboard, and the clipboard managers
 * people like on the Mac).
 *
 * THE HISTORY is the kernel's (abi/clipboard.h "THE HISTORY"): off unless
 * the person turns it on here. While on, the last 10, 25, 50 or 100 items
 * they copy are kept (pinned ones besides, up to 25), for "Paste again".
 * The choice is saved in the system domain ([clipboard], system_prefs.h)
 * and handed to the kernel at once from here, and by the desktop at every
 * login (the kernel switches the history off at each log-out, and forgets
 * the unpinned items then if "Clear at log-out" is on).
 *
 * PRIVACY. Never kept: what a program copies as private
 * (CLIPBOARD_PRIVATE), and nothing at all from password boxes (kui's never
 * copy). The history is the logged-in person's only: other accounts'
 * programs get -EPERM, agents are refused by the kernel's agent gate, and
 * this page is person-only. The items' text is DRAWN by a painter, not
 * given as text, so it is on the screen for the person and in no meaning
 * tree an agent reads (as keepfiles' recovery key): the rows are named
 * "Clipboard item 3, text, 42 bytes" and the like - honest state without
 * the content (docs/AI.md 3.1).
 *
 * Big pictures (over 4 MB in all) are copied and pasted as always but
 * not kept; everything kept together stays under 64 MB, the oldest
 * unpinned items going first. Pins are kept in memory: a restart forgets
 * them (PLAN.md K883).
 */
#include "settingsapp.h"
#include "clipboard.h"

enum { ID_HISTORY = 1, ID_SIZE, ID_CLEAR_AT_LOGOUT, ID_PASTE, ID_PIN, ID_DELETE, ID_CLEAR,
       ID_CLEAR_NOW };

#define ITEMS_MAX   (CLIPBOARD_HISTORY_MAX + CLIPBOARD_HISTORY_PINS_MAX + 1)
#define REFRESH_MS  2000

static struct clipboard_history_entry items[ITEMS_MAX];
static int item_count;
static int list_error;                  /* the last LIST's error, or 0      */
static struct clipboard_info now_info;
static bool now_known;
static uint64_t version;                /* the painters' (what they draw)   */
static uint64_t loaded_at;

/* One painter per row, each drawing its item's preview. */
static struct kui_painter painters[ITEMS_MAX];

static uint64_t fnv(uint64_t h, const void *data, size_t size)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < size; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

/* Read the history and what is on the clipboard now; the painters'
 * version changes only when what they show does. */
static void load(void)
{
    static uint64_t last_hash;
    long n = clipboard_history_list(items, ITEMS_MAX);
    list_error = n < 0 ? (int)n : 0;
    item_count = n < 0 ? 0 : (n > (long)ITEMS_MAX ? (int)ITEMS_MAX : (int)n);
    now_known = clipboard_info(&now_info) == 0;
    uint64_t h = fnv(0xcbf29ce484222325ull, &item_count, sizeof item_count);
    for (int i = 0; i < item_count; i++)
        h = fnv(h, &items[i], sizeof items[i]);
    if (h != last_hash) {
        last_hash = h;
        version++;
    }
    loaded_at = uptime_ms();
}

/* The kernel's history as the person chose (saved by the caller). */
static void apply(const struct system_prefs *p)
{
    struct clipboard_history_config c = {
        .enabled = p->clip_history, .max_items = p->clip_history_size,
        .clear_at_logout = p->clip_clear_at_logout,
    };
    int err = clipboard_history_configure(&c);
    if (err < 0)
        app_toast(true, "Saved, but the clipboard can't take it now: %s.", error_name(err));
}

static void enter(void)
{
    load();
}

static bool tick(void)
{
    if (uptime_ms() - loaded_at < REFRESH_MS)
        return false;
    uint64_t before = version;
    load();
    return version != before;
}

/* What an item holds, in words (no content): "Text, 42 bytes". */
static void kind_text(const struct clipboard_history_entry *e, char *out, size_t size)
{
    char bytes[32];
    if (e->formats & (1u << CLIPBOARD_IMAGE)) {
        size_words(e->size[CLIPBOARD_IMAGE], bytes, sizeof bytes);
        snprintf(out, size, "A picture, %s", bytes);
    } else if (e->formats & (1u << CLIPBOARD_FILES)) {
        size_words(e->size[CLIPBOARD_FILES], bytes, sizeof bytes);
        snprintf(out, size, "Files and folders (their paths, %s)", bytes);
    } else {
        size_words(e->size[CLIPBOARD_TEXT], bytes, sizeof bytes);
        snprintf(out, size, "Text, %s", bytes);
    }
}

/* "Copied at 14:05" (today) or "Copied 2026-12-28 14:05"; "" when the
 * clock wasn't known. */
static void when_text(int64_t copied, char *out, size_t size)
{
    if (copied <= 0) {
        snprintf(out, size, "When it was copied isn't known");
        return;
    }
    struct date_time dt, today;
    time_from_unix(copied, &dt);
    int64_t t = 0;
    if (unix_time(&t) == 0) {
        time_from_unix(t, &today);
        if (today.year == dt.year && today.month == dt.month && today.day == dt.day) {
            snprintf(out, size, "Copied at %02u:%02u", dt.hour, dt.minute);
            return;
        }
    }
    snprintf(out, size, "Copied %d-%02u-%02u %02u:%02u", (int)dt.year, dt.month, dt.day, dt.hour,
             dt.minute);
}

/* An item's preview, drawn (never in the meaning tree). */
static void paint_item(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    const struct clipboard_history_entry *e = user;
    const char *text = e->preview;
    char picture[64];
    if (text[0] == '\0') {
        kind_text(e, picture, sizeof picture);
        text = picture;
    }
    gfx_draw_text_in(s, kui_theme_font(theme, KUI_F_BODY, scale), r, text, GFX_ALIGN_LEFT,
                     kui_theme_color(theme, KUI_C_TEXT));
}

static void view_item(kui_ui *ui, int i)
{
    const struct clipboard_history_entry *e = &items[i];
    char name[96], kind[64], when[48], detail[128];
    kind_text(e, kind, sizeof kind);
    when_text(e->copied, when, sizeof when);
    snprintf(detail, sizeof detail, "%s%s. %s", e->pinned ? "Pinned. " : "", kind, when);
    snprintf(name, sizeof name, "Clipboard item %d: %s (shown on the screen only)", i + 1, kind);
    painters[i] = (struct kui_painter){ .paint = paint_item, .user = &items[i],
                                        .version = version };
    kui_row(ui, .key = kui_key_n("item", e->id), .width = KUI_GROW, .gap = 8,
            .align_y = KUI_CENTER, .pad = { .left = 14, .right = 14, .top = 8, .bottom = 8 }) {
        kui_column(ui, KUI_KEY("words"), .width = KUI_GROW, .gap = 2) {
            kui_custom(ui, KUI_KEY("preview"), .width = KUI_GROW, .height = KUI_FIXED(20),
                       .painter = &painters[i], .name = name);
            kui_text(ui, detail, KUI_KEY("detail"), .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3), .width = KUI_GROW);
        }
        char label[64];
        snprintf(label, sizeof label, "Paste item %d again", i + 1);
        kui_button(ui, "Paste Again", KUI_KEY("paste"), .msg = PMC(ID_PASTE, i), .name = label);
        snprintf(label, sizeof label, "%s item %d", e->pinned ? "Unpin" : "Pin", i + 1);
        kui_button(ui, e->pinned ? "Unpin" : "Pin", KUI_KEY("pin"), .msg = PMC(ID_PIN, i),
                   .name = label);
        snprintf(label, sizeof label, "Delete item %d from the history", i + 1);
        kui_button(ui, "Delete", KUI_KEY("delete"), .msg = PMC(ID_DELETE, i), .name = label);
    }
}

static void view(kui_ui *ui)
{
    struct system_prefs p;
    app_system_prefs(&p);
    char line[160];
    if (list_error == -EPERM)
        snprintf(line, sizeof line, "Only the person logged in has a clipboard");
    else if (!p.clip_history)
        snprintf(line, sizeof line, "History is off: only the last thing copied is kept");
    else
        snprintf(line, sizeof line, "History is on: %d item%s kept", item_count,
                 item_count == 1 ? "" : "s");
    part_hero(ui, ICON_CLIPBOARD, "Clipboard", line,
              p.clip_history && list_error == 0 ? DOT_GOOD : DOT_GREY);

    /* What is on it now. */
    part_heading(ui, "On the clipboard now");
    part_card_open(ui, "now");
    char what[96] = "Nothing";
    if (now_known && now_info.formats != 0) {
        struct clipboard_history_entry e = { .formats = now_info.formats };
        memcpy(e.size, now_info.size, sizeof e.size);
        kind_text(&e, what, sizeof what);
    }
    part_value(ui, "Holds", (now_info.flags & CLIPBOARD_CUT) ? "Cut: pasting moves the files"
                                                             : "Copied, ready to paste", what);
    part_line(ui);
    part_action(ui, "Clear the clipboard", "Empty it now (the history keeps its items)",
                "Clear", ID_CLEAR_NOW, 0, PART_NORMAL, now_known && now_info.formats != 0);
    part_close(ui);

    /* The history's settings. */
    part_heading(ui, "History");
    part_card_open(ui, "history");
    part_switch(ui, "Clipboard history",
                "Keep the last items you copy, to paste them again. Only you see them", ID_HISTORY,
                p.clip_history, list_error != -EPERM);
    part_line(ui);
    static const char *const sizes[SYSTEM_CLIP_HISTORY_SIZE_COUNT] = { "10", "25", "50", "100" };
    int chosen = 1;
    for (int i = 0; i < SYSTEM_CLIP_HISTORY_SIZE_COUNT; i++)
        if (system_clip_history_sizes[i] == p.clip_history_size)
            chosen = i;
    part_choices(ui, "Items to keep", "Pinned items besides (up to 25)", ID_SIZE, sizes,
                 SYSTEM_CLIP_HISTORY_SIZE_COUNT, chosen, p.clip_history);
    part_line(ui);
    part_switch(ui, "Clear at log-out", "Forget the items not pinned when you log out",
                ID_CLEAR_AT_LOGOUT, p.clip_clear_at_logout, p.clip_history);
    part_close(ui);
    part_note(ui, "Never kept: anything from a password box, what a program marks as private, "
                  "and pictures over 4 MB (they are still copied and pasted). Agents can't "
                  "see or use the history. Pinned items stay until you unpin them or restart "
                  "the computer.");

    if (!p.clip_history && item_count == 0)
        return;
    part_heading(ui, "Items");
    part_card_open(ui, "items");
    if (item_count == 0)
        part_value(ui, "Nothing yet", "What you copy from now on appears here", NULL);
    for (int i = 0; i < item_count; i++) {
        if (i > 0)
            part_line(ui);
        view_item(ui, i);
    }
    part_close(ui);
    if (item_count > 0) {
        part_card_open(ui, "clear");
        part_action(ui, "Clear history", "Forget every item that isn't pinned", "Clear History",
                    ID_CLEAR, 0, PART_DANGER, true);
        part_close(ui);
    }
}

static void save(struct system_prefs *p)
{
    if (app_save_system(p))
        apply(p);
}

/* `value` is the choice (a segment, a row); a switch's new state is in
 * m->value (a self-test calls with m NULL and the state in value). */
static void update(int id, int value, const struct kui_msg *m)
{
    bool on = m != NULL ? m->value != 0 : value != 0;
    struct system_prefs p;
    app_system_prefs(&p);
    int err = 0;
    switch (id) {
    case ID_HISTORY:
        if (p.clip_history != on) {
            p.clip_history = on;
            save(&p);
        }
        break;
    case ID_SIZE:
        if (value >= 0 && value < SYSTEM_CLIP_HISTORY_SIZE_COUNT &&
            p.clip_history_size != system_clip_history_sizes[value]) {
            p.clip_history_size = (uint8_t)system_clip_history_sizes[value];
            save(&p);
        }
        break;
    case ID_CLEAR_AT_LOGOUT:
        if (p.clip_clear_at_logout != on) {
            p.clip_clear_at_logout = on;
            save(&p);
        }
        break;
    case ID_PASTE:
        if (value >= 0 && value < item_count) {
            int64_t r = clipboard_history_restore(items[value].id);
            if (r < 0)
                err = (int)r;
            else
                app_toast(false, "On the clipboard again: paste it where you like.");
        }
        break;
    case ID_PIN:
        if (value >= 0 && value < item_count) {
            err = clipboard_history_pin(items[value].id, !items[value].pinned);
            if (err == -ENOSPC) {
                app_toast(true, "No room for another pin: 25 at most, and pins may hold half "
                                "the history's 64 MB. Unpin one first.");
                err = 0;
            }
        }
        break;
    case ID_DELETE:
        if (value >= 0 && value < item_count)
            err = clipboard_history_delete(items[value].id);
        break;
    case ID_CLEAR: {
        long n = clipboard_history_clear(false);
        if (n < 0)
            err = (int)n;
        else
            app_toast(false, "%ld item%s forgotten (pinned ones kept).", n, n == 1 ? "" : "s");
        break;
    }
    case ID_CLEAR_NOW:
        err = clipboard_clear(0);
        break;
    default:
        break;
    }
    if (err == -ENOENT)
        app_toast(true, "That item is gone from the history already.");
    else if (err < 0)
        app_toast(true, "The clipboard said no: %s.", error_name(err));
    load();
}

/* For the selftest: how many items the page shows. */
int clipboard_page_items(void)
{
    return item_count;
}

const struct page page_clipboard = {
    .name = "Clipboard",
    .key = "clipboard",
    .aliases = "clipboard-history|paste",
    .keywords = "On the clipboard now|Clear the clipboard|Clipboard history|"
                "History=Clipboard history|Paste again=Clipboard history|"
                "Items to keep|Clear at log-out|Copy=On the clipboard now",
    .icon = ICON_CLIPBOARD,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .person_only = true,
};
