/*
 * notify.c - notifications: toasts, and the bell's list of past ones.
 *
 *                                       +------------------------------+
 *   a toast, under the panel's right    | [i]  USB drive          17:53 |
 *   end (above the taskbar's, Classic): |      "STICK" is ready         |
 *                                       +------------------------------+
 *
 * A notification comes from the desktop itself (a drive plugged in...)
 * or from any program of the session: WM_NOTIFY in the window protocol,
 * wm_notify() in the window library, the `notify` command. It shows as a
 * toast for a few seconds - a click sends it away sooner - at most
 * TOASTS_SHOWN at a time, and is kept in the bell's list (the panel's
 * bell, which carries a dot while there are unseen ones) until cleared.
 *
 * TWO SETTINGS (desktop.conf, [notifications]; desktop_prefs.h has the
 * rules, the Settings app's Notifications page changes them):
 *   do_not_disturb  no toasts at all - each notification only goes into
 *                   the bell's list (and lights its dot), to be read when
 *                   you choose
 *   toast_seconds   how long a toast stays up (4-30, normally 6)
 * Both are read when a notification arrives, from the settings the main
 * loop keeps fresh, so a change counts from the next one.
 *
 * PER APP (notify_rules.h; Settings > Notifications, "Apps"). A program's
 * notification is named by the subject the kernel checked for its sender
 * (process_subject: "app:NAME", "bin:NAME", "path:/..."), so an app can't
 * pass for another by its file's name. If the person switched that
 * subject off ("notifications" domain), the notification is dropped -
 * not shown, not in the bell's list - and counted, with every one shown,
 * in the record ("notifyrecord", written by the desktop alone, at most
 * every NOTIFY_RECORD_SAVE_MS): Settings lists every sender from it, and
 * nothing is dropped without a trace. A path too long for a subject is
 * named by its end ("path:/…/build/tool"). A sender that ended before it
 * could be asked about can't be named, and its notification is refused
 * and counted apart (fresh review: shown, it let a switched-off app's
 * child slip past the switch); wm_notify waits for the desktop's word
 * that it was named (protocol.h, WM_NOTIFY), so a program that ends at
 * once, like the `notify` command, is named all the same (K897). The
 * desktop's own notifications (drives, the battery) come from no program
 * and are never switched off.
 */
#include "desktop.h"
#include "desktop_prefs.h"
#include "notify_rules.h"
#include "lib/time.h"

#define TOAST_W        340
#define TOAST_H        72
#define TOAST_GAP      8
#define TOASTS_SHOWN   3
#define HISTORY        20
#define CENTER_W       360
#define ROW_H          70
#define HEADER_H       44

struct note {
    char     title[WM_NOTIFY_TITLE_MAX];
    char     body[WM_NOTIFY_BODY_MAX];
    char     icon[WM_ICON_MAX];
    char     when[8];                   /* "17:53"                          */
    uint64_t until;                     /* the toast goes then (0: gone)    */
};

static struct {
    struct note history[HISTORY];       /* [0] the newest                   */
    int         count;
    int         unseen;
    int         hover;                  /* the list: row under the pointer  */
    bool        clear_hover;
} nt;

int notify_unseen(void)
{
    return nt.unseen;
}

static void copy_clean(char *dst, const char *src, size_t size)
{
    strlcpy(dst, src != NULL ? src : "", size);
    for (char *p = dst; *p != '\0'; p++)
        if ((unsigned char)*p < 0x20)
            *p = ' ';                   /* no newlines or control codes */
}

/* --------------------------------------------------------------- toasts -- */

static int toasts_up(void)
{
    int n = 0;
    for (int i = 0; i < nt.count && n < TOASTS_SHOWN; i++)
        if (nt.history[i].until != 0)
            n++;
    return n;
}

/* Where toast number `slot` goes (0: nearest the bar). */
static struct gfx_rect toast_rect(int slot)
{
    int32_t x = desktop.work.x + desktop.work.w - TOAST_W - 12;
    if (desktop.layout == LAYOUT_CLASSIC)
        return gfx_rect_make(x, desktop.work.y + desktop.work.h - 12 - TOAST_H -
                                    slot * (TOAST_H + TOAST_GAP),
                             TOAST_W, TOAST_H);
    return gfx_rect_make(x, desktop.work.y + 12 + slot * (TOAST_H + TOAST_GAP), TOAST_W, TOAST_H);
}

/* The area every toast can be in, for repainting. */
static struct gfx_rect toasts_area(void)
{
    struct gfx_rect a = toast_rect(0), b = toast_rect(TOASTS_SHOWN - 1);
    return gfx_rect_inset(gfx_rect_union(a, b), -12);
}

static void draw_note(struct gfx_surface *s, const struct note *n, struct gfx_rect r)
{
    const struct app_icon *icon = icon_get(n->icon[0] != '\0' ? n->icon : "info");
    gfx_blit_scaled(s, gfx_rect_make(r.x + 14, r.y + 14, 32, 32), &icon->medium,
                    gfx_surface_rect(&icon->medium), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    int32_t tx = r.x + 58, tw = r.w - 58 - 12;
    int32_t when_w = gfx_text_width(desktop.font_small, n->when) + 4;
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(tx, r.y + 10, tw - when_w - 6, 20),
                     n->title, GFX_ALIGN_LEFT, FLAT_TEXT);
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(tx + tw - when_w, r.y + 10, when_w, 20),
                     n->when, GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
    gfx_draw_text_wrapped(s, desktop.font, gfx_rect_make(tx, r.y + 30, tw, r.h - 34), n->body,
                          GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
}

void notify_draw(struct gfx_surface *s)
{
    int slot = 0;
    for (int i = 0; i < nt.count && slot < TOASTS_SHOWN; i++) {
        const struct note *n = &nt.history[i];
        if (n->until == 0)
            continue;
        struct gfx_rect r = toast_rect(slot++);
        if (gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, -12), s->clip)))
            continue;
        draw_popup_shadow(s, r, 10);
        draw_flyout(s, r, 10);
        draw_note(s, n, r);
    }
}

/* ------------------------------------------------------------- per app -- */

static struct {
    struct settings     *switches;      /* NOTIFY_DOMAIN: Settings writes it  */
    struct settings     *file;          /* NOTIFY_RECORD_DOMAIN: ours alone   */
    struct notify_record rec;
    bool                 opened;
    uint64_t             saved_at;
    uint64_t             unnamed;       /* refused: sender gone before naming */
} pa;

static void per_app_open(void)
{
    if (pa.opened)
        return;
    pa.opened = true;
    pa.switches = settings_open(NOTIFY_DOMAIN);      /* NULL: all allowed  */
    pa.file = settings_open(NOTIFY_RECORD_DOMAIN);   /* NULL: kept in memory */
    notify_record_load(pa.file, &pa.rec);
}

/* Name the sender: its checked subject, or a path cut to its end. */
int notify_sender_subject(int64_t pid, char out[NOTIFY_SUBJECT_MAX])
{
    char subject[STATS_SUBJECT_MAX];
    int err = process_subject(pid, subject);
    if (err == 0) {
        strlcpy(out, subject, NOTIFY_SUBJECT_MAX);
        return notify_subject_ok(out) ? 0 : -EINVAL;
    }
    if (err != -ENAMETOOLONG)
        return err;
    static struct process_details d;
    err = process_details(pid, &d);
    if (err < 0)
        return err;
    /* "path:/…" + the path's last bytes from a '/', to fit */
    static const char head[] = "path:/\xE2\x80\xA6";
    size_t room = NOTIFY_SUBJECT_MAX - 1 - (sizeof head - 1);
    size_t len = strnlen(d.path, sizeof d.path);
    const char *tail = d.path + (len > room ? len - room : 0);
    while (*tail != '\0' && *tail != '/')
        tail++;
    if (*tail == '\0')
        return -ENAMETOOLONG;          /* one part longer than the room */
    snprintf(out, NOTIFY_SUBJECT_MAX, "%s%s", head, tail);
    return notify_subject_ok(out) ? 0 : -EINVAL;
}

bool notify_from_subject(const char *subject, const char *title, const char *body,
                         const char *icon)
{
    per_app_open();
    int64_t now = 0;
    desktop_unix_time(&now);
    if (subject == NULL) {
        /* No switch can be asked about a sender nobody can name: refused,
         * and counted, so nothing is dropped without a trace. */
        pa.unnamed++;
        (void)title;
        (void)body;
        (void)icon;
        return false;
    }
    if (pa.switches != NULL)
        (void)settings_refresh(pa.switches);   /* a switch counts at once */
    bool allowed = notify_app_allowed(pa.switches, subject);
    (void)notify_record_note(&pa.rec, subject, allowed, now);
    if (allowed)
        notify(title, body, icon);
    return allowed;
}

void notify_from(int64_t pid, const char *title, const char *body, const char *icon)
{
    char subject[NOTIFY_SUBJECT_MAX];
    (void)notify_from_subject(notify_sender_subject(pid, subject) == 0 ? subject : NULL, title,
                              body, icon);
}

/* The record to its file, at most every NOTIFY_RECORD_SAVE_MS (from
 * notify_tick); `now` forces it (the self-test, the desktop's end). */
static void record_save(bool now)
{
    if (!pa.rec.dirty || pa.file == NULL)
        return;
    if (!now && pa.saved_at != 0 && desktop.now - pa.saved_at < NOTIFY_RECORD_SAVE_MS)
        return;
    pa.saved_at = desktop.now != 0 ? desktop.now : 1;
    int err = notify_record_store(pa.file, &pa.rec);
    if (err == 0)
        err = settings_save(pa.file);
    if (err < 0) {
        /* kept in memory and tried again later; said once per failure run */
        static bool said;
        if (!said)
            program_log(LOG_PROBLEM, "desktop: the notifications' record can't be saved: %s",
                        error_name(err));
        said = true;
        return;
    }
    pa.rec.dirty = false;
}

void notify_record_flush(void)
{
    record_save(true);
}

/* ------------------------------------------------------------ self-test -- */

#define CHECK SELFTEST_CHECK

/* The per-app rules in `root` (`desktop --selftest`): a switched-off
 * sender's notifications dropped and counted, others shown; the switch
 * read again at once; the record saved, read back, and its limit; a real
 * sender (ourselves) named by the kernel; a hostile record file. */
void notify_selftest(const char *root)
{
    char dir[FILE_PATH_MAX];
    snprintf(dir, sizeof dir, "%s/notify-config", root);
    CHECK(dir_create(dir) == 0, "made %s", dir);
    settings_close(pa.switches);
    settings_close(pa.file);
    memset(&pa, 0, sizeof pa);
    pa.opened = true;
    pa.switches = settings_open_in(dir, NOTIFY_DOMAIN);
    pa.file = settings_open_in(dir, NOTIFY_RECORD_DOMAIN);
    CHECK(pa.switches != NULL && pa.file != NULL, "the test's settings opened");
    if (pa.switches == NULL || pa.file == NULL)
        return;
    int before = nt.count;

    /* who we are, by the kernel: this program is /bin/desktop */
    char subject[NOTIFY_SUBJECT_MAX];
    CHECK(notify_sender_subject(getpid(), subject) == 0 && strcmp(subject, "bin:desktop") == 0,
          "named %s", subject);
    CHECK(notify_sender_subject(999999, subject) == -ESRCH, "no such sender");

    /* Settings switches "app:chatty" off (another settings object, as
     * the Settings app would) */
    struct settings *other = settings_open_in(dir, NOTIFY_DOMAIN);
    char key[NOTIFY_KEY_SIZE];
    CHECK(notify_key("app:chatty", key) == 0, "a key");
    CHECK(other != NULL && settings_set_bool(other, NOTIFY_SECTION_APPS, key, false) == 0 &&
              settings_save(other) == 0, "switched off");
    CHECK(!notify_from_subject("app:chatty", "Buy now", "50% off", "info"), "dropped");
    CHECK(nt.count == before, "not in the bell's list");
    CHECK(notify_from_subject("bin:files", "Copied", "3 files", "files"), "shown");
    CHECK(nt.count == before + 1 && strcmp(nt.history[0].title, "Copied") == 0, "in the list");
    /* a sender nobody can name (gone already): refused, counted apart
     * (the fresh review: shown, it slipped past its parent's switch) */
    CHECK(!notify_from_subject(NULL, "Ended", "x", "info"), "an unnamed sender refused");
    CHECK(pa.unnamed == 1, "and counted apart");
    notify_from(999999, "Gone", "y", "info");
    CHECK(pa.unnamed == 2 && nt.count == before + 1, "a gone sender's: refused too");
    /* switched back on: counts at once */
    CHECK(settings_set_bool(other, NOTIFY_SECTION_APPS, key, true) == 0 &&
              settings_save(other) == 0, "switched on");
    CHECK(notify_from_subject("app:chatty", "Hello", "again", "info"), "shown now");
    settings_close(other);
    const struct notify_sender *c = notify_record_find(&pa.rec, "app:chatty");
    CHECK(c != NULL && c->shown == 1 && c->dropped == 1, "counted both ways");

    /* the record: not saved twice within NOTIFY_RECORD_SAVE_MS; read back */
    uint64_t was_now = desktop.now;
    desktop.now = 50000;
    pa.saved_at = 0;
    record_save(false);
    CHECK(!pa.rec.dirty, "saved");
    CHECK(notify_from_subject("bin:files", "Again", "", "files"), "shown");
    desktop.now = 50000 + NOTIFY_RECORD_SAVE_MS - 1;
    record_save(false);
    CHECK(pa.rec.dirty, "not saved again so soon");
    desktop.now = 50000 + NOTIFY_RECORD_SAVE_MS;
    record_save(false);
    CHECK(!pa.rec.dirty, "saved after the wait");
    desktop.now = was_now;
    struct settings *again = settings_open_in(dir, NOTIFY_RECORD_DOMAIN);
    static struct notify_record back;
    notify_record_load(again, &back);
    const struct notify_sender *f = notify_record_find(&back, "bin:files");
    c = notify_record_find(&back, "app:chatty");
    CHECK(back.count == 2 && f != NULL && f->shown == 2 && c != NULL && c->dropped == 1,
          "read back: %u senders", back.count);
    /* a hostile file: a key not the subject's, a bad subject, junk counts */
    char k2[NOTIFY_KEY_SIZE];
    CHECK(notify_key("bin:other", k2) == 0, "a key");
    settings_set_string(again, "subject", k2, "bin:pretender");
    settings_set_string(again, "subject", "s0000000000000000", "nonsense");
    settings_set_int(again, "shown", f->key, -5);
    notify_record_load(again, &back);
    f = notify_record_find(&back, "bin:files");
    CHECK(back.count == 2 && notify_record_find(&back, "bin:pretender") == NULL &&
              f != NULL && f->shown == 0, "hostile entries skipped or read as 0");
    settings_close(again);

    /* the limit: senders past NOTIFY_SENDERS_MAX push the oldest out of
     * the file too */
    for (int i = 0; i < NOTIFY_SENDERS_MAX + 3; i++) {
        snprintf(subject, sizeof subject, "bin:p%d", i);
        (void)notify_from_subject(subject, "n", "", "info");
    }
    record_save(true);
    again = settings_open_in(dir, NOTIFY_RECORD_DOMAIN);
    notify_record_load(again, &back);
    CHECK(back.count == NOTIFY_SENDERS_MAX && notify_record_find(&back, "app:chatty") == NULL &&
              notify_record_find(&back, "bin:p66") != NULL, "kept %u", back.count);
    settings_close(again);

    /* leave the list and the record as they were */
    nt.count = before;
    settings_close(pa.switches);
    settings_close(pa.file);
    memset(&pa, 0, sizeof pa);
}
#undef CHECK

const struct notify_record *notify_record_now(uint64_t *unnamed)
{
    per_app_open();
    if (unnamed != NULL)
        *unnamed = pa.unnamed;
    return &pa.rec;
}

void notify(const char *title, const char *body, const char *icon)
{
    if (nt.count == HISTORY)
        nt.count--;                     /* the oldest goes */
    memmove(&nt.history[1], &nt.history[0], (size_t)nt.count * sizeof nt.history[0]);
    nt.count++;
    struct note *n = &nt.history[0];
    memset(n, 0, sizeof *n);
    copy_clean(n->title, title, sizeof n->title);
    copy_clean(n->body, body, sizeof n->body);
    copy_clean(n->icon, icon, sizeof n->icon);
    int64_t seconds = 0;
    desktop_unix_time(&seconds);
    struct date_time dt;
    time_from_unix(seconds, &dt);
    snprintf(n->when, sizeof n->when, "%02u:%02u", dt.hour, dt.minute);
    /* Do Not Disturb: into the list only (until 0 = no toast). */
    bool dnd = settings_get_bool(desktop.settings, "notifications", "do_not_disturb", false);
    uint32_t toast_s = prefs_toast_seconds(settings_get_int(
        desktop.settings, "notifications", "toast_seconds", PREFS_TOAST_SECONDS_DEFAULT));
    n->until = prefs_toast_shown(dnd) ? uptime_ms() + toast_s * 1000ull : 0;
    /* Only the newest TOASTS_SHOWN stay up. */
    int up = 0;
    for (int i = 0; i < nt.count; i++)
        if (nt.history[i].until != 0 && ++up > TOASTS_SHOWN)
            nt.history[i].until = 0;
    if (nt.unseen < 99)
        nt.unseen++;
    damage(toasts_area());
    if (popup.kind == POPUP_NOTIFY)
        damage(popup.rect);
    damage(bar_rect());
}

/* A click on a toast sends it away. */
bool notify_pointer(const struct input_event *e)
{
    if (toasts_up() == 0)
        return false;
    int slot = 0;
    for (int i = 0; i < nt.count && slot < TOASTS_SHOWN; i++) {
        struct note *n = &nt.history[i];
        if (n->until == 0)
            continue;
        if (gfx_rect_contains(toast_rect(slot++), e->x, e->y)) {
            if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT)) {
                n->until = 0;
                damage(toasts_area());
            }
            return true;
        }
    }
    return false;
}

uint64_t notify_tick(void)
{
    uint64_t next = UINT64_MAX;
    bool changed = false;
    if (pa.rec.dirty) {
        record_save(false);
        if (pa.rec.dirty && pa.file != NULL)
            next = pa.saved_at + NOTIFY_RECORD_SAVE_MS > desktop.now
                       ? pa.saved_at + NOTIFY_RECORD_SAVE_MS - desktop.now : 1;
    }
    for (int i = 0; i < nt.count; i++) {
        struct note *n = &nt.history[i];
        if (n->until == 0)
            continue;
        if (desktop.now >= n->until) {
            n->until = 0;
            changed = true;
        } else if (n->until - desktop.now < next) {
            next = n->until - desktop.now;
        }
    }
    if (changed)
        damage(toasts_area());
    return next;
}

/* ------------------------------------------------------------ the list -- */

static struct gfx_rect clear_rect(void)
{
    struct gfx_rect p = popup.rect;
    int32_t w = gfx_text_width(desktop.font, "Clear all") + 16;
    return gfx_rect_make(p.x + p.w - 12 - w, p.y + 10, w, 24);
}

static struct gfx_rect row_rect(int i)
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + 6, p.y + HEADER_H + i * ROW_H, p.w - 12, ROW_H);
}

static int rows_fit(void)
{
    return (popup.rect.h - HEADER_H - 6) / ROW_H;
}

void draw_bell(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    /* The dome, the rim and the clapper. */
    gfx_draw_line_smooth(s, cx - 5.0f, cy + 3.0f, cx - 5.0f, cy - 2.0f, 1.6f, color);
    gfx_draw_line_smooth(s, cx + 5.0f, cy + 3.0f, cx + 5.0f, cy - 2.0f, 1.6f, color);
    gfx_draw_line_smooth(s, cx - 5.0f, cy - 2.0f, cx - 2.5f, cy - 5.5f, 1.6f, color);
    gfx_draw_line_smooth(s, cx + 5.0f, cy - 2.0f, cx + 2.5f, cy - 5.5f, 1.6f, color);
    gfx_draw_line_smooth(s, cx - 2.5f, cy - 5.5f, cx + 2.5f, cy - 5.5f, 1.6f, color);
    gfx_draw_line_smooth(s, cx - 7.0f, cy + 3.5f, cx + 7.0f, cy + 3.5f, 1.6f, color);
    gfx_fill_circle(s, cx, cy + 6.0f, 1.8f, color);
    gfx_fill_circle(s, cx, cy - 6.8f, 1.1f, color);
}

static void center_draw(struct gfx_surface *s)
{
    struct gfx_rect p = popup.rect;
    draw_popup_shadow(s, p, 10);
    draw_flyout(s, p, 10);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(p.x + 16, p.y + 10, 200, 24),
                     "Notifications", GFX_ALIGN_LEFT, FLAT_TEXT);
    if (nt.count == 0) {
        draw_bell(s, (float)p.x + (float)p.w / 2.0f, (float)p.y + 74.0f, FLAT_TEXT_DIM);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(p.x, p.y + 92, p.w, 22),
                         "No notifications", GFX_ALIGN_CENTER, FLAT_TEXT_DIM);
        return;
    }
    struct gfx_rect c = clear_rect();
    if (nt.clear_hover)
        draw_flat_hover(s, c, 6, false);
    gfx_draw_text_in(s, desktop.font, c, "Clear all", GFX_ALIGN_CENTER, FLAT_ACCENT);
    gfx_draw_hline(s, p.x + 12, p.y + HEADER_H - 4, p.w - 24, look.separator);
    int fit = rows_fit();
    for (int i = 0; i < nt.count && i < fit; i++) {
        struct gfx_rect r = row_rect(i);
        if (i == nt.hover)
            draw_flat_hover(s, r, 8, false);
        draw_note(s, &nt.history[i], r);
    }
}

static bool center_pointer(const struct input_event *e)
{
    int hover = -1;
    for (int i = 0; i < nt.count && i < rows_fit(); i++)
        if (gfx_rect_contains(row_rect(i), e->x, e->y))
            hover = i;
    bool on_clear = nt.count > 0 && gfx_rect_contains(clear_rect(), e->x, e->y);
    if (hover != nt.hover || on_clear != nt.clear_hover) {
        nt.hover = hover;
        nt.clear_hover = on_clear;
        damage(popup.rect);
    }
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (up && on_clear) {
        nt.count = 0;
        nt.hover = -1;
        damage(toasts_area());
        popup_close();
    } else if (up && hover >= 0) {
        /* A click on one forgets it. */
        memmove(&nt.history[hover], &nt.history[hover + 1],
                (size_t)(nt.count - hover - 1) * sizeof nt.history[0]);
        nt.count--;
        nt.hover = -1;
        damage(toasts_area());
        damage(popup.rect);
    }
    return true;
}

static bool center_key(const struct input_event *e)
{
    if (e->action != KEY_ACTION_RELEASE && e->key == KEY_ESCAPE)
        popup_close();
    return true;
}

static void center_closed(void)
{
    damage(bar_rect());
}

void notify_center_toggle(struct gfx_rect anchor)
{
    if (popup.kind == POPUP_NOTIFY) {
        popup_close();
        return;
    }
    /* Opening the list: everything in it has been seen, and the toasts
     * would only repeat it. */
    nt.unseen = 0;
    for (int i = 0; i < nt.count; i++)
        nt.history[i].until = 0;
    damage(toasts_area());
    int shown = nt.count < 7 ? nt.count : 7;
    int32_t h = nt.count == 0 ? 136 : HEADER_H + shown * ROW_H + 6;
    int32_t x = anchor.x + anchor.w / 2 - CENTER_W / 2;
    if (x + CENTER_W > desktop.width - 4)
        x = desktop.width - 4 - CENTER_W;
    if (x < 4)
        x = 4;
    struct gfx_rect place = desktop.layout == LAYOUT_CLASSIC
        ? gfx_rect_make(x, desktop.work.y + desktop.work.h - 4 - h, CENTER_W, h)
        : panel_flyout(anchor, x, CENTER_W, h);
    nt.hover = -1;
    nt.clear_hover = false;
    struct popup p = {
        .kind = POPUP_NOTIFY,
        .rect = place,
        .draw = center_draw,
        .pointer = center_pointer,
        .key = center_key,
        .closed = center_closed,
    };
    popup_open(&p);
    damage(bar_rect());
}
