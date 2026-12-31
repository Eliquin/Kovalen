/*
 * notify.c - notifications: the islands that pop up, and the bell's list
 * of past ones (K1310; docs/NOTIFICATIONS.md).
 *
 *                    panel
 *   ==============================================
 *                      | distance (Settings, 0-48 px, 10)
 *      +--------------------------------------------+
 *      | (o) Recorder is using the microphone [Stop] |  the privacy island
 *      +--------------------------------------------+  (micpill.c): first
 *      +--------------------------------------------+
 *      | [icon] Transfers done                    X  |  the newest
 *      |        3 files copied to STICK              |
 *      +--------------------------------------------+
 *
 * A notification comes from the desktop itself (the battery, Transfers,
 * a Calendar reminder...) or from any program of the session: WM_NOTIFY
 * in the window protocol, wm_notify() in the window library, the
 * `notify` command. It always goes into the bell's list (the panel's
 * bell, which carries a dot while there are unseen ones) until cleared,
 * and - unless pop-ups are off or Do Not Disturb is on - pops up as an
 * ISLAND: a rounded surface (the theme's island tokens) with the app's
 * icon, the title in bold, one line of the body cut with "…", and an X.
 *
 * WHAT THE PERSON CAN DO WITH ONE
 *   pointer over it   its timer stops while the pointer is there, and
 *                     nothing in the stack moves under the pointer
 *   X                 closes the island (it stays in the bell's list)
 *   double-click      opens what sent it: the sender's window brought
 *                     forward, or its app started (a program's, named by
 *                     the subject the kernel checked: "app:NAME" or
 *                     "bin:NAME" -> that catalogue entry, never anything
 *                     the message says); the desktop's own open their
 *                     place (Transfers, Settings > Power, Calendar...).
 *                     Then the island goes. A single click does nothing
 *                     else (the owner: double-click opens).
 *
 * THE STACK. At most ISLANDS_SHOWN (3) are up, the privacy island counted
 * among them (it is micpill.c's, always nearest the anchor). The newest
 * notification shows nearest the anchor; when the stack is full the
 * oldest one up goes back to wait, keeping its time left, and comes back
 * when there is room - so what just happened is always the first thing
 * seen, and nothing is lost before it was shown its full time. While the
 * pointer is over any island the stack doesn't change (no arrival pushes
 * what the person is reading or aiming at). At most ISLANDS_MAX wait;
 * past that the oldest waiting one is let go (still in the bell's list).
 *
 * WHERE (islands.h does the arithmetic): from the panel's edge - top
 * centre under a top panel, bottom centre above a bottom one or the
 * Classic taskbar, from the side (top-aligned) of a left or right panel -
 * or the edge or corner the person chose. They slide in from that edge
 * over the theme's long motion (none with "reduce motion"), clipped to the
 * work area so they come out from under the panel; the others glide to
 * their new places.
 *
 * SETTINGS (desktop.conf, [notifications]; desktop_prefs.h has the rules,
 * Settings > Notifications changes them):
 *   do_not_disturb      no pop-ups: each notification only goes into the
 *                       bell's list (and lights its dot)
 *   popups              pop-ups at all (off: the bell only)
 *   toast_seconds       how long an island stays up (4-30, normally 6)
 *   toast_until_closed  until the person closes it instead
 *   popup_position      follow the panel, or an edge or corner
 *   popup_distance      px from the panel (0-48, normally 10)
 * Position, distance and the pop-up switch are followed at once (the
 * main loop's settings look); duration and Do Not Disturb count from the
 * next notification. The privacy island follows position and distance
 * but none of the rest: it shows whatever they say.
 *
 * WHAT AN AGENT SEES (docs/AI.md 3.1): notify_islands_describe names each
 * island - kind, sender, title, body, time left, its actions - as
 * volume_flyout_describe does for the sound flyout; the shell has no
 * meaning tree for agents yet (K680), so today only the desktop's
 * self-test reads it, and no agent can press X, Open or Stop: those stay
 * the person's.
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
#include "islands.h"
#include "notify_rules.h"
#include "lib/time.h"
#include <stdarg.h>

#define HISTORY        20
#define CENTER_W       360
#define ROW_H          70
#define HEADER_H       44

#define ISLANDS_MAX     16              /* up and waiting                   */
#define ISLAND_H        60
#define ISLAND_W_MIN    320
#define ISLAND_W_MAX    480
#define ISLAND_PAD      14
#define ISLAND_ICON     32
#define ISLAND_X        28              /* the close button's circle        */
#define ISLAND_FOREVER  UINT64_MAX      /* "until I close it"               */
#define DOUBLE_CLICK_MS 500             /* as the desktop's icons (icons.c) */
#define FRAME_MS        16              /* a slide's steps                   */

struct note {
    char     title[WM_NOTIFY_TITLE_MAX];
    char     body[WM_NOTIFY_BODY_MAX];
    char     icon[WM_ICON_MAX];
    char     when[8];                   /* "17:53"                          */
    char     subject[NOTIFY_SUBJECT_MAX];   /* a program's ("" the desktop's) */
    int64_t  pid;                       /* that program (0: none)           */
    uint8_t  open;                      /* enum notify_open                 */
    char     command[NOTIFY_COMMAND_MAX];   /* NOTIFY_OPEN_COMMAND's        */
    uint32_t seq;                       /* which notification (islands)     */
};

static void notify_note(const char *title, const char *body, const char *icon,
                        const char *subject, int64_t pid, enum notify_open open,
                        const char *command);

static struct {
    struct note history[HISTORY];       /* [0] the newest                   */
    int         count;
    int         unseen;
    int         hover;                  /* the list: row under the pointer  */
    bool        clear_hover;
    uint32_t    seq;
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

/* -------------------------------------------------------------- islands -- */

struct island {
    struct note n;
    bool        up;                     /* shown (else waiting)             */
    uint64_t    left;                   /* ms left while not counting       */
    uint64_t    deadline;               /* counting: it goes then; else 0   */
    bool        hover, x_hover, x_down;
    bool        placed;                 /* target is where it is going      */
    struct gfx_rect target, from;       /* the slide: from -> target        */
    uint64_t    moved_at;
};

static struct {
    struct island q[ISLANDS_MAX];       /* [0] the newest                   */
    int         count;
    struct gfx_rect privacy;            /* where micpill draws (empty: none) */
    struct gfx_rect drawn;              /* what the last layout covered     */
    bool        over;                   /* the pointer is over an island    */
    uint32_t    click_seq;              /* the last click's island, and when */
    uint64_t    click_at;
    bool        read;                   /* the settings below were read     */
    bool        popups;
    enum prefs_popup_position position;
    uint32_t    distance;
} is;

static void islands_settings(void)
{
    is.read = true;
    is.popups = settings_get_bool(desktop.settings, "notifications", "popups", true);
    is.position = prefs_popup_position(
        settings_get_string(desktop.settings, "notifications", "popup_position", "taskbar"));
    is.distance = prefs_popup_distance(settings_get_int(
        desktop.settings, "notifications", "popup_distance", PREFS_POPUP_DISTANCE_DEFAULT));
}

/* The edge the panel (Pantheon) or the taskbar (Classic: the bottom) is on. */
static enum island_edge follow_edge(void)
{
    if (desktop.layout == LAYOUT_CLASSIC)
        return ISLAND_EDGE_BOTTOM;
    const struct panel_shape *sh = panel_shape_now();
    switch (sh != NULL ? sh->edge : PANEL_EDGE_TOP) {
    case PANEL_EDGE_BOTTOM: return ISLAND_EDGE_BOTTOM;
    case PANEL_EDGE_LEFT:   return ISLAND_EDGE_LEFT;
    case PANEL_EDGE_RIGHT:  return ISLAND_EDGE_RIGHT;
    default:                return ISLAND_EDGE_TOP;
    }
}

static struct island_spot spot_now(void)
{
    if (!is.read)
        islands_settings();
    return island_spot_for(is.position, follow_edge());
}

static struct island_box box_of(struct gfx_rect r)
{
    return (struct island_box){ r.x, r.y, r.w, r.h };
}

static struct gfx_rect rect_of(struct island_box b)
{
    return gfx_rect_make(b.x, b.y, b.w, b.h);
}

/* Where island i is drawn now (mid-slide or settled). */
static struct gfx_rect shown_rect(const struct island *i)
{
    if (!i->up || !i->placed)
        return gfx_rect_make(0, 0, 0, 0);
    uint64_t t = desktop.now >= i->moved_at ? desktop.now - i->moved_at : 0;
    return rect_of(island_moving(box_of(i->from), box_of(i->target), t, look.motion_long));
}

static bool moving(const struct island *i)
{
    return i->up && i->placed && look.motion_long != 0 &&
           desktop.now - i->moved_at < look.motion_long;
}

static struct gfx_rect close_rect(struct gfx_rect r)
{
    return gfx_rect_make(r.x + r.w - ISLAND_PAD - ISLAND_X, r.y + (r.h - ISLAND_X) / 2,
                         ISLAND_X, ISLAND_X);
}

static int32_t island_width(const struct note *n)
{
    if (desktop.font == NULL || desktop.font_bold == NULL)
        return ISLAND_W_MIN;            /* no screen (the icons' self-test) */
    int32_t text = gfx_text_width(desktop.font_bold, n->title);
    int32_t body = gfx_text_width(desktop.font, n->body);
    if (body > text)
        text = body;
    int32_t w = ISLAND_PAD + ISLAND_ICON + 12 + text + 12 + ISLAND_X + ISLAND_PAD;
    return w < ISLAND_W_MIN ? ISLAND_W_MIN : w > ISLAND_W_MAX ? ISLAND_W_MAX : w;
}

/* Its time counts only while it is up and the pointer is not on it. */
static void set_counting(struct island *i, bool counting)
{
    if (i->left == ISLAND_FOREVER)
        counting = false;
    if (counting && i->deadline == 0)
        i->deadline = desktop.now + i->left;
    else if (!counting && i->deadline != 0) {
        i->left = i->deadline > desktop.now ? i->deadline - desktop.now : 0;
        i->deadline = 0;
    }
}

static void island_remove(int k)
{
    if (k < 0 || k >= is.count)
        return;
    memmove(&is.q[k], &is.q[k + 1], (size_t)(is.count - k - 1) * sizeof is.q[0]);
    is.count--;
}

/*
 * Lay the stack out again: who is up (the newest that fit beside the
 * privacy island, unless the pointer is on the stack), whose time counts,
 * where each goes (a slide starts where its place changed), and the
 * repaint of what moved. Cheap (at most ISLANDS_SHOWN boxes): run on every
 * change and every pass of the main loop, so a moved panel, a changed
 * setting or the privacy island coming and going are followed at once.
 */
static void islands_layout_at(int32_t px, int32_t py)
{
    struct island_spot spot = spot_now();
    int32_t pw = 0, ph = 0;
    bool privacy = micpill_island_size(&pw, &ph);
    int room = ISLANDS_SHOWN - (privacy ? 1 : 0);

    /* the pointer: over which (as drawn now) */
    bool over = privacy && gfx_rect_contains(is.privacy, px, py);
    for (int k = 0; k < is.count; k++) {
        struct island *i = &is.q[k];
        i->hover = i->up && gfx_rect_contains(shown_rect(i), px, py);
        over = over || i->hover;
    }
    is.over = over;

    /* who is up: the newest `room`; under the pointer only fewer (the
     * privacy island came: the limit holds even then) */
    int up = 0;
    for (int k = 0; k < is.count; k++) {
        struct island *i = &is.q[k];
        bool want = over ? i->up && up < room : up < room;
        if (want)
            up++;
        if (i->up != want) {
            i->up = want;
            i->placed = false;
        }
        set_counting(i, i->up && !over);   /* the pointer on the stack holds it all */
    }

    /* where: the privacy island first, then the ones up, newest first */
    int32_t w[ISLANDS_SHOWN], h[ISLANDS_SHOWN];
    struct island *who[ISLANDS_SHOWN];
    int n = 0;
    if (privacy) {
        w[n] = pw;
        h[n] = ph;
        who[n++] = NULL;
    }
    for (int k = 0; k < is.count && n < ISLANDS_SHOWN; k++)
        if (is.q[k].up) {
            w[n] = island_width(&is.q[k].n);
            h[n] = ISLAND_H;
            who[n++] = &is.q[k];
        }
    struct island_box boxes[ISLANDS_SHOWN];
    int laid = n > 0 ? island_layout(box_of(desktop.work), spot, (int32_t)is.distance, w, h, n,
                                     boxes) : 0;
    struct gfx_rect covered = gfx_rect_make(0, 0, 0, 0);
    is.privacy = gfx_rect_make(0, 0, 0, 0);
    for (int k = 0; k < laid; k++) {
        struct gfx_rect to = rect_of(boxes[k]);
        if (who[k] == NULL) {
            is.privacy = to;            /* never slides: it shows at once */
            covered = gfx_rect_union(covered, to);
            continue;
        }
        struct island *i = who[k];
        if (!i->placed || i->target.x != to.x || i->target.y != to.y ||
            i->target.w != to.w || i->target.h != to.h) {
            i->from = i->placed ? shown_rect(i)
                                : rect_of(island_entry(boxes[k], spot.edge,
                                                       (int32_t)is.distance));
            i->target = to;
            i->moved_at = desktop.now;
            i->placed = true;
        }
        covered = gfx_rect_union(covered, gfx_rect_union(shown_rect(i), i->target));
        if (moving(i))
            covered = gfx_rect_union(covered, i->from);
    }
    for (int k = 0; k < is.count; k++)
        if (!is.q[k].up)
            is.q[k].placed = false;
    /* repaint what the islands covered and cover now (shadows included);
     * damage is merged per frame, so an unchanged area costs nothing more
     * than the rectangle */
    covered = gfx_rect_empty(covered) ? covered : gfx_rect_inset(covered, -14);
    struct gfx_rect was = is.drawn;
    bool same = was.x == covered.x && was.y == covered.y && was.w == covered.w &&
                was.h == covered.h;
    is.drawn = covered;
    if (!same) {
        damage(was);
        damage(covered);
    }
}

/* As above, with the pointer where the desktop last put it. */
static void islands_layout(void)
{
    islands_layout_at(desktop.pointer_x, desktop.pointer_y);
}

/* Something in the islands changed: lay out and repaint them all. */
static void islands_changed(void)
{
    struct gfx_rect was = is.drawn;
    islands_layout();
    damage(was);
    damage(is.drawn);
}

void notify_islands_changed(void)
{
    islands_changed();
}

struct gfx_rect notify_privacy_rect(void)
{
    return is.privacy;
}

void notify_settings_changed(void)
{
    bool was = is.popups;
    islands_settings();
    if (was && !is.popups)
        is.count = 0;                   /* off: the bell's list only, now */
    islands_changed();
}

static void draw_x(struct gfx_surface *s, struct gfx_rect r, bool hot, bool down)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    if (hot || down)
        shell_circle_state(s, cx, cy, (float)r.w / 2.0f, shell_state_of(hot, down), 0x26, false);
    uint32_t c = hot ? FLAT_TEXT : FLAT_TEXT_DIM;
    gfx_draw_line_smooth(s, cx - 4.5f, cy - 4.5f, cx + 4.5f, cy + 4.5f, 1.6f, c);
    gfx_draw_line_smooth(s, cx - 4.5f, cy + 4.5f, cx + 4.5f, cy - 4.5f, 1.6f, c);
}

/* The surface every island is drawn on (micpill.c's too). */
void draw_island_surface(struct gfx_surface *s, struct gfx_rect r, uint32_t edge, int32_t width)
{
    int32_t radius = look.radius_island > 0 ? look.radius_island : 18;
    if (radius > r.h / 2)
        radius = r.h / 2;
    draw_popup_shadow(s, r, radius);
    gfx_fill_round_rect(s, r, radius, look.island);
    gfx_draw_round_rect(s, r, radius, width, edge);
}

static void draw_island(struct gfx_surface *s, const struct island *i, struct gfx_rect r)
{
    draw_island_surface(s, r, look.island_edge, 1);
    const struct note *n = &i->n;
    const struct app_icon *icon = icon_get(n->icon[0] != '\0' ? n->icon : "info");
    gfx_blit_scaled(s, gfx_rect_make(r.x + ISLAND_PAD, r.y + (r.h - ISLAND_ICON) / 2,
                                     ISLAND_ICON, ISLAND_ICON),
                    &icon->medium, gfx_surface_rect(&icon->medium),
                    GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    struct gfx_rect x = close_rect(r);
    int32_t tx = r.x + ISLAND_PAD + ISLAND_ICON + 12, tw = x.x - 12 - tx;
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(tx, r.y + 10, tw, 20), n->title,
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(tx, r.y + 30, tw, 20), n->body,
                     GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
    draw_x(s, x, i->x_hover, i->x_down);
}

void notify_draw(struct gfx_surface *s)
{
    if (is.count == 0 || gfx_rect_empty(gfx_rect_intersect(is.drawn, s->clip)))
        return;
    /* within the work area: an arriving island comes out from under the
     * panel, never over it */
    struct gfx_rect clip = s->clip;
    s->clip = gfx_rect_intersect(clip, desktop.work);
    for (int k = is.count - 1; k >= 0; k--) {        /* the newest on top */
        const struct island *i = &is.q[k];
        struct gfx_rect r = shown_rect(i);
        if (gfx_rect_empty(r) || gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, -14),
                                                                   s->clip)))
            continue;
        draw_island(s, i, r);
    }
    s->clip = clip;
}

/* ---------------------------------------------------- opening the sender -- */

/* The catalogue entry a checked subject names: "app:NAME" (an installed
 * app) or "bin:NAME" (a program of Kovalen's); -1 for a path or nothing. */
static int app_of_subject(const char *subject)
{
    if (strncmp(subject, "app:", 4) != 0 && strncmp(subject, "bin:", 4) != 0)
        return -1;
    return app_index_of(subject + 4);
}

/* Bring forward the sender's window, or one of its app's, or start the
 * app. False: nothing to open. Pids are never reused (the kernel's
 * next_pid only grows), so a window of that pid is the sender's. */
static bool open_sender(const struct note *n)
{
    struct window *mine = NULL, *app_window = NULL;
    int app = app_of_subject(n->subject);
    for (int k = stack_count - 1; k >= 0; k--) {
        struct window *w = stack[k];
        if (mine == NULL && n->pid > 0 && w->client != NULL && w->client->pid == n->pid)
            mine = w;
        if (app_window == NULL && app >= 0 && w->app == app)
            app_window = w;
    }
    if (mine != NULL || app_window != NULL) {
        window_activate(mine != NULL ? mine : app_window);
        return true;
    }
    if (app < 0)
        return false;
    app_launch(app, NULL);              /* says so itself if it can't */
    return true;
}

static bool island_open(const struct note *n)
{
    switch (n->open) {
    case NOTIFY_OPEN_SENDER:
        return open_sender(n);
    case NOTIFY_OPEN_TRANSFERS:
        transfers_open_window();
        return true;
    case NOTIFY_OPEN_COMMAND: {
        int err = program_launch(n->command);
        if (err < 0)
            program_log(LOG_PROBLEM, "desktop: a notification's \"%s\" didn't start: %s",
                        n->command, error_name(err));
        return err == 0;
    }
    default:
        return false;
    }
}

/* What a double-click opens, in words ("" none): for the description. */
static void open_words(const struct note *n, char *out, size_t size)
{
    out[0] = '\0';
    if (n->open == NOTIFY_OPEN_TRANSFERS) {
        strlcpy(out, "Transfers", size);
    } else if (n->open == NOTIFY_OPEN_COMMAND) {
        strlcpy(out, n->command, size);
    } else if (n->open == NOTIFY_OPEN_SENDER) {
        int app = app_of_subject(n->subject);
        if (app >= 0)
            strlcpy(out, apps[app].name, size);
        else if (n->pid > 0 && client_of(n->pid) != NULL)
            strlcpy(out, "its window", size);
    }
}

/* ------------------------------------------------------------- the stack -- */

static int island_find(uint32_t seq)
{
    for (int k = 0; k < is.count; k++)
        if (is.q[k].n.seq == seq)
            return k;
    return -1;
}

/* A new notification's island, nearest the anchor; `ms` its time (0:
 * until closed). */
static void island_push(const struct note *n, uint64_t ms)
{
    if (is.count == ISLANDS_MAX)
        is.count--;                     /* the oldest waiting one goes */
    memmove(&is.q[1], &is.q[0], (size_t)is.count * sizeof is.q[0]);
    is.count++;
    struct island *i = &is.q[0];
    memset(i, 0, sizeof *i);
    i->n = *n;
    i->left = ms == 0 ? ISLAND_FOREVER : ms;
    islands_changed();
}

static void islands_clear(void)
{
    is.count = 0;
    islands_changed();
}

/* A click on X closes one; a double-click opens what sent it. The
 * pointer over the stack holds it (islands_layout reads where it is). */
bool notify_pointer(const struct input_event *e)
{
    if (is.count == 0)
        return false;
    islands_layout_at(e->x, e->y);      /* hover as of this event */
    int k = -1;
    for (int j = 0; j < is.count; j++)
        if (is.q[j].up && gfx_rect_contains(shown_rect(&is.q[j]), e->x, e->y))
            k = j;
    for (int j = 0; j < is.count; j++) {
        struct island *i = &is.q[j];
        bool on_x = j == k && gfx_rect_contains(close_rect(shown_rect(i)), e->x, e->y);
        if (on_x != i->x_hover) {
            i->x_hover = on_x;
            damage(shown_rect(i));
        }
        if (j != k)
            i->x_down = false;
    }
    if (k < 0)
        return false;
    struct island *i = &is.q[k];
    bool press = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool release = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (press && i->x_hover) {
        i->x_down = true;
        damage(shown_rect(i));
    } else if (release && i->x_down) {
        bool close = i->x_hover;
        i->x_down = false;
        damage(shown_rect(i));
        if (close) {
            island_remove(k);           /* kept in the bell's list */
            islands_changed();
        }
    } else if (release && !i->x_hover) {
        uint32_t seq = i->n.seq;
        if (is.click_seq == seq && desktop.now - is.click_at < DOUBLE_CLICK_MS) {
            is.click_seq = 0;
            if (island_open(&i->n)) {
                k = island_find(seq);   /* opening may have notified */
                island_remove(k);
                islands_changed();
            }
        } else {
            is.click_seq = seq;
            is.click_at = desktop.now;
        }
    }
    return true;                        /* the island is over what is below */
}

/* --------------------------------------------------------- description -- */

/* `text` into out at *at, quotes and backslashes escaped. */
static void put_quoted(char *out, size_t size, size_t *at, const char *text)
{
    for (const char *p = text; *p != '\0' && *at + 3 < size; p++) {
        if (*p == '"' || *p == '\\')
            out[(*at)++] = '\\';
        out[(*at)++] = *p;
    }
    out[*at] = '\0';
}

static void put(char *out, size_t size, size_t *at, const char *format, ...)
{
    if (*at >= size)
        return;
    va_list args;
    va_start(args, format);
    int n = vsnprintf(out + *at, size - *at, format, args);
    va_end(args);
    if (n > 0)
        *at = (size_t)n < size - *at ? *at + (size_t)n : size - 1;
}

size_t notify_islands_describe(char *out, size_t size)
{
    if (size == 0)
        return 0;
    size_t at = 0;
    out[0] = '\0';
    int slot = 1;
    char privacy[256];
    if (micpill_describe(privacy, sizeof privacy) > 0)
        put(out, size, &at, "island slot=%d kind=privacy %s actions=\"Stop\"\n", slot++,
            privacy);
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < is.count; k++) {
            const struct island *i = &is.q[k];
            if (i->up != (pass == 0))
                continue;
            if (pass == 0)
                put(out, size, &at, "island slot=%d kind=message", slot++);
            else
                put(out, size, &at, "waiting kind=message");
            put(out, size, &at, " sender=\"");
            put_quoted(out, size, &at, i->n.subject[0] != '\0' ? i->n.subject : "kovalen");
            put(out, size, &at, "\" title=\"");
            put_quoted(out, size, &at, i->n.title);
            put(out, size, &at, "\" body=\"");
            put_quoted(out, size, &at, i->n.body);
            put(out, size, &at, "\"");
            if (i->left == ISLAND_FOREVER)
                put(out, size, &at, " time_left=until-closed");
            else
                put(out, size, &at, " time_left=%llums%s",
                    (unsigned long long)(i->deadline != 0 ? i->deadline - desktop.now : i->left),
                    i->deadline != 0 ? "" : " paused");
            char what[64];
            open_words(&i->n, what, sizeof what);
            put(out, size, &at, " actions=\"Close");
            if (what[0] != '\0') {
                put(out, size, &at, ", Open ");
                put_quoted(out, size, &at, what);
            }
            put(out, size, &at, "\"\n");
        }
    return at;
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

/* A program's (pid: its process, for a double-click to find its window;
 * 0 for the self-test's made-up senders). */
static bool from_subject(int64_t pid, const char *subject, const char *title, const char *body,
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
        notify_note(title, body, icon, subject, pid, NOTIFY_OPEN_SENDER, "");
    return allowed;
}

bool notify_from_subject(const char *subject, const char *title, const char *body,
                         const char *icon)
{
    return from_subject(0, subject, title, body, icon);
}

void notify_from(int64_t pid, const char *title, const char *body, const char *icon)
{
    char subject[NOTIFY_SUBJECT_MAX];
    (void)from_subject(pid, notify_sender_subject(pid, subject) == 0 ? subject : NULL, title,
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

    /* leave the list, the islands and the record as they were */
    nt.count = before;
    is.count = 0;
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

uint64_t notify_tick(void)
{
    uint64_t next = UINT64_MAX;
    if (pa.rec.dirty) {
        record_save(false);
        if (pa.rec.dirty && pa.file != NULL)
            next = pa.saved_at + NOTIFY_RECORD_SAVE_MS > desktop.now
                       ? pa.saved_at + NOTIFY_RECORD_SAVE_MS - desktop.now : 1;
    }
    bool gone = false;
    for (int k = is.count - 1; k >= 0; k--)
        if (is.q[k].deadline != 0 && desktop.now >= is.q[k].deadline) {
            island_remove(k);
            gone = true;
        }
    if (gone)
        islands_changed();
    else
        islands_layout();
    for (int k = 0; k < is.count; k++) {
        const struct island *i = &is.q[k];
        if (i->deadline != 0 && i->deadline - desktop.now < next)
            next = i->deadline - desktop.now;
        if (moving(i)) {
            damage(gfx_rect_inset(gfx_rect_union(i->from, i->target), -14));
            if (next > FRAME_MS)
                next = FRAME_MS;
        }
    }
    return next;
}


/* ------------------------------------------------------- a notification -- */

/* Into the bell's list, and up as an island unless pop-ups are off or Do
 * Not Disturb is on. */
static void notify_note(const char *title, const char *body, const char *icon,
                        const char *subject, int64_t pid, enum notify_open open,
                        const char *command)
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
    copy_clean(n->subject, subject, sizeof n->subject);
    n->pid = pid;
    n->open = (uint8_t)open;
    copy_clean(n->command, command, sizeof n->command);
    if (++nt.seq == 0)
        nt.seq = 1;                     /* 0 is "no island" */
    n->seq = nt.seq;
    int64_t seconds = 0;
    desktop_unix_time(&seconds);
    struct date_time dt;
    time_from_unix(seconds, &dt);
    snprintf(n->when, sizeof n->when, "%02u:%02u", dt.hour, dt.minute);
    if (!is.read)
        islands_settings();
    bool dnd = settings_get_bool(desktop.settings, "notifications", "do_not_disturb", false);
    if (prefs_popup_shown(is.popups, dnd)) {
        uint64_t ms = prefs_popup_ms(
            settings_get_int(desktop.settings, "notifications", "toast_seconds",
                             PREFS_TOAST_SECONDS_DEFAULT),
            settings_get_bool(desktop.settings, "notifications", "toast_until_closed", false));
        island_push(n, ms);
    }
    if (nt.unseen < 99)
        nt.unseen++;
    if (popup.kind == POPUP_NOTIFY)
        damage(popup.rect);
    damage(bar_rect());
}

void notify(const char *title, const char *body, const char *icon)
{
    notify_note(title, body, icon, "", 0, NOTIFY_OPEN_NONE, "");
}

void notify_open(const char *title, const char *body, const char *icon, enum notify_open open,
                 const char *command)
{
    if (open == NOTIFY_OPEN_SENDER)
        open = NOTIFY_OPEN_NONE;        /* the desktop's own have no sender */
    if (open == NOTIFY_OPEN_COMMAND && (command == NULL || command[0] == '\0'))
        open = NOTIFY_OPEN_NONE;
    notify_note(title, body, icon, "", 0, open, open == NOTIFY_OPEN_COMMAND ? command : "");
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

/* A row of the bell's list: as before the islands (unchanged, K1310). */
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
        islands_clear();                /* nothing left to pop up either */
        popup_close();
    } else if (up && hover >= 0) {
        /* A click on one forgets it, and its island if it is waiting. */
        island_remove(island_find(nt.history[hover].seq));
        memmove(&nt.history[hover], &nt.history[hover + 1],
                (size_t)(nt.count - hover - 1) * sizeof nt.history[0]);
        nt.count--;
        nt.hover = -1;
        islands_changed();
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
    /* Opening the list: everything in it has been seen, and the islands
     * would only repeat it (the privacy island is not in the list, and
     * stays). */
    nt.unseen = 0;
    islands_clear();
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

/* ------------------------------------------------------ the shell scene -- */

void notify_scene_from(const char *subject, int64_t pid, const char *title, const char *body,
                       const char *icon)
{
    notify_note(title, body, icon, subject, pid, NOTIFY_OPEN_SENDER, "");
}

int notify_bell_count(void)
{
    return nt.count;
}

void notify_scene_reset(void)
{
    nt.count = 0;
    nt.unseen = 0;
    is.count = 0;
    is.click_seq = 0;
    islands_settings();
    islands_changed();
}
