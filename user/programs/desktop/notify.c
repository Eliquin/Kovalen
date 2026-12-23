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
 */
#include "desktop.h"
#include "desktop_prefs.h"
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
    const struct icon *icon = icon_get(n->icon[0] != '\0' ? n->icon : "info");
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
    gfx_draw_hline(s, p.x + 12, p.y + HEADER_H - 4, p.w - 24, gfx_rgba(0x80, 0x80, 0x80, 0x50));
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
    int32_t y = desktop.layout == LAYOUT_CLASSIC ? desktop.work.y + desktop.work.h - 4 - h
                                                 : desktop.work.y + 4;
    nt.hover = -1;
    nt.clear_hover = false;
    struct popup p = {
        .kind = POPUP_NOTIFY,
        .rect = gfx_rect_make(x, y, CENTER_W, h),
        .draw = center_draw,
        .pointer = center_pointer,
        .key = center_key,
        .closed = center_closed,
    };
    popup_open(&p);
    damage(bar_rect());
}
